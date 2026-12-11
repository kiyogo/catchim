mod ffmpeg;

use ffmpeg::Ffmpeg;
use serde::Deserialize;
use serde_json::{json, value::RawValue, Value};
use std::{
    io::{self, BufRead, Read, Write},
    path::{Path, PathBuf},
};
use vecp_core::{
    check_version, Action, Change, Error, FrameRate, Recording, Result, Session, AUDIO_RATE,
    MAX_BATCH, VERSION,
};

const MAX_LINE_BYTES: u64 = 8 * 1024 * 1024;

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct Envelope<'a> {
    protocol: String,
    version: String,
    #[serde(borrow)]
    request: &'a RawValue,
}

#[derive(Deserialize)]
#[serde(tag = "type", deny_unknown_fields)]
enum Request {
    #[serde(rename = "capabilities")]
    Capabilities,
    #[serde(rename = "project.create")]
    Create { fps: FrameRate },
    #[serde(rename = "timeline.inspect")]
    Inspect,
    #[serde(rename = "actions.apply")]
    Apply {
        expected_revision: u64,
        actions: Vec<Action<ImportSource>>,
    },
    #[serde(rename = "history.undo")]
    Undo { expected_revision: u64 },
    #[serde(rename = "history.redo")]
    Redo { expected_revision: u64 },
    #[serde(rename = "history.events")]
    Events,
    #[serde(rename = "history.replay")]
    Replay { recording: Recording },
    #[serde(rename = "export.video")]
    Export {
        expected_revision: u64,
        path: PathBuf,
        width: u32,
        height: u32,
    },
}

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
struct ImportSource {
    path: PathBuf,
}

impl ImportSource {
    fn resolve(action: Action<Self>, fps: FrameRate) -> Result<Action> {
        Ok(match action {
            Action::Import { id, source } => Action::Import {
                id,
                source: Ffmpeg::import(&source.path, fps)?,
            },
            Action::Append { id, media, source } => Action::Append { id, media, source },
            Action::Split { clip, at, right } => Action::Split { clip, at, right },
            Action::Trim { clip, source } => Action::Trim { clip, source },
            Action::Merge { left, right } => Action::Merge { left, right },
            Action::Transition { right, frames } => Action::Transition { right, frames },
            Action::ApplyEffect { clip, effect } => Action::ApplyEffect { clip, effect },
            Action::AddAudio {
                id,
                media,
                source,
                at,
            } => Action::AddAudio {
                id,
                media,
                source,
                at,
            },
            Action::Mix { clip, gain } => Action::Mix { clip, gain },
        })
    }
}

fn capabilities() -> Value {
    json!({
        "requests": [
            "capabilities", "project.create", "timeline.inspect", "actions.apply",
            "history.undo", "history.redo", "history.events", "history.replay", "export.video"
        ],
        "actions": [
            "media.import", "timeline.append", "timeline.split", "timeline.trim",
            "timeline.merge", "transition.set", "effect.apply", "audio.add", "audio.mix"
        ],
        "effects": {"color.saturation": {"amount": {"min": 0, "max": 3}}},
        "transitions": ["dissolve"],
        "audio_sample_rate": AUDIO_RATE,
        "max_batch": MAX_BATCH,
        "max_line_bytes": MAX_LINE_BYTES,
        "export": {"backend": "ffmpeg", "format": "mp4", "video": "h264", "audio": "aac"}
    })
}

fn dispatch(session: &mut Option<Session>, body: &[u8]) -> Result<Value> {
    let envelope: Envelope = serde_json::from_slice(body)
        .map_err(|error| Error::new("invalid_request", error.to_string()))?;
    check_version(&envelope.protocol, &envelope.version)?;
    let request = serde_json::from_str(envelope.request.get())
        .map_err(|error| Error::new("invalid_request", error.to_string()))?;
    let request = match request {
        Request::Capabilities => return Ok(capabilities()),
        Request::Create { fps } => return initialize(session, || Session::new(fps)),
        Request::Replay { recording } => return initialize(session, || Session::replay(recording)),
        request => request,
    };
    let session = session
        .as_mut()
        .ok_or_else(|| Error::new("no_project", "Create or replay a project first"))?;
    match request {
        Request::Inspect => {
            let timeline = session.timeline();
            let video_spans: Vec<_> = timeline
                .video_spans()
                .map(|(video, range)| json!({"clip": video.id, "timeline": range}))
                .collect();
            Ok(json!({
                "fps": session.fps(), "timeline": timeline,
                "video_spans": video_spans, "duration_frames": timeline.duration()
            }))
        }
        Request::Apply {
            expected_revision,
            actions,
        } => {
            session.check_revision(expected_revision)?;
            if !(1..=MAX_BATCH).contains(&actions.len()) {
                return Err(Error::new(
                    "invalid_action",
                    format!("Batch requires 1 to {MAX_BATCH} actions"),
                ));
            }
            let actions = actions
                .into_iter()
                .enumerate()
                .map(|(index, action)| {
                    ImportSource::resolve(action, session.fps()).map_err(|err| err.at(index))
                })
                .collect::<Result<Vec<_>>>()?;
            session.apply(expected_revision, Change::Batch { actions })?;
            Ok(json!({}))
        }
        Request::Undo { expected_revision } => {
            session.apply(expected_revision, Change::Undo)?;
            Ok(json!({}))
        }
        Request::Redo { expected_revision } => {
            session.apply(expected_revision, Change::Redo)?;
            Ok(json!({}))
        }
        Request::Events => Ok(json!({"recording": session.recording()})),
        Request::Export {
            expected_revision,
            path,
            width,
            height,
        } => {
            session.check_revision(expected_revision)?;
            Ffmpeg::export(
                session.timeline(),
                session.fps(),
                Path::new(&path),
                width,
                height,
            )?;
            Ok(json!({"path": path, "duration_frames": session.timeline().duration()}))
        }
        Request::Capabilities | Request::Create { .. } | Request::Replay { .. } => unreachable!(),
    }
}

fn initialize(
    session: &mut Option<Session>,
    new_session: impl FnOnce() -> Result<Session>,
) -> Result<Value> {
    if session.is_some() {
        return Err(Error::new(
            "project_exists",
            "Start a new process for a new project",
        ));
    }
    *session = Some(new_session()?);
    Ok(json!({}))
}

fn main() -> io::Result<()> {
    let mut input = io::stdin().lock();
    let mut output = io::BufWriter::new(io::stdout().lock());
    let mut session = None;
    let mut line = Vec::new();
    loop {
        line.clear();
        if input
            .by_ref()
            .take(MAX_LINE_BYTES + 1)
            .read_until(b'\n', &mut line)?
            == 0
        {
            break;
        }
        let oversized = line.len() as u64 > MAX_LINE_BYTES;
        let result = if oversized {
            Err(Error::new(
                "invalid_request",
                "Input line exceeds the size limit",
            ))
        } else {
            dispatch(&mut session, &line)
        };
        let revision = session.as_ref().map(Session::revision);
        let mut response = json!({"protocol": "VECP", "version": VERSION, "revision": revision});
        match result {
            Ok(result) => response["result"] = result,
            Err(error) => response["error"] = json!(error),
        }
        serde_json::to_writer(&mut output, &response)?;
        output.write_all(b"\n")?;
        output.flush()?;
        if oversized {
            break;
        }
    }
    Ok(())
}
