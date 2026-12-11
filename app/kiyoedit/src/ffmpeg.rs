use serde::Deserialize;
use std::{fmt::Write as _, fs, path::Path, process::Command};
use tempfile::Builder;
use vecp_core::{
    Clip, Error, FrameRange, FrameRate, Media, Result, Timeline, AUDIO_RATE, MAX_FRAMES,
};

const INPUT_FORMATS: &str = "mov,mp4,m4a,3gp,3g2,mj2,wav,flac,mp3,ogg,aac";

#[derive(Deserialize)]
struct Probe {
    streams: Vec<Stream>,
}

#[derive(Deserialize)]
struct Stream {
    codec_type: String,
    index: u32,
    start_pts: Option<i64>,
    duration_ts: Option<i64>,
    time_base: String,
    nb_frames: Option<String>,
    disposition: Option<Disposition>,
}

#[derive(Deserialize)]
struct Disposition {
    attached_pic: u8,
}

impl Stream {
    fn fraction(&self, ticks: i64) -> Result<(i128, i128)> {
        let (numerator, denominator) = self
            .time_base
            .split_once('/')
            .and_then(|(n, d)| Some((n.parse::<u32>().ok()?, d.parse::<u32>().ok()?)))
            .filter(|&(n, d)| n > 0 && d > 0)
            .ok_or_else(|| media_error("A stream has no valid time base"))?;
        Ok((
            i128::from(ticks) * i128::from(numerator),
            i128::from(denominator),
        ))
    }

    fn duration(&self) -> Result<(i128, i128)> {
        let ticks = self
            .duration_ts
            .filter(|&ticks| ticks > 0)
            .ok_or_else(|| media_error("A stream has no positive duration"))?;
        self.fraction(ticks)
    }

    fn origin_samples(&self) -> Result<i128> {
        let (n, d) = self.fraction(self.start_pts.unwrap_or(0))?;
        Ok((n * i128::from(AUDIO_RATE) + n.signum() * (d / 2)) / d)
    }
}

pub struct Ffmpeg;

impl Ffmpeg {
    pub fn import(path: &Path, fps: FrameRate) -> Result<Media> {
        let path = local_file(path)?;
        let probe = probe(&path)?;
        let video = probe.streams.iter().find(|stream| {
            stream.codec_type == "video"
                && !stream
                    .disposition
                    .as_ref()
                    .is_some_and(|d| d.attached_pic != 0)
        });
        let audio = probe
            .streams
            .iter()
            .find(|stream| stream.codec_type == "audio");
        let primary = video
            .or(audio)
            .ok_or_else(|| media_error("No video or audio stream"))?;
        let (n, d) = primary.duration()?;
        let frames = n * i128::from(fps.numerator) / (d * i128::from(fps.denominator));
        if !(1..=i128::from(MAX_FRAMES)).contains(&frames) {
            return Err(media_error(
                "Stream duration is outside the supported timeline range",
            ));
        }
        let audio_offset_samples = if let (Some(video), Some(audio)) = (video, audio) {
            i64::try_from(audio.origin_samples()? - video.origin_samples()?)
                .map_err(|_| media_error("Audio offset is out of range"))?
        } else {
            0
        };
        Ok(Media {
            path: path
                .to_str()
                .ok_or_else(|| media_error("Use a UTF-8 media path"))?
                .to_owned(),
            source_frames: frames as u64,
            video_stream: video.map(|stream| stream.index),
            audio_stream: audio.map(|stream| stream.index),
            audio_offset_samples,
        })
    }

    pub fn export(
        timeline: &Timeline,
        fps: FrameRate,
        target: &Path,
        width: u32,
        height: u32,
    ) -> Result<()> {
        let duration = timeline.duration();
        if duration == 0 {
            return Err(render_error("Export requires a video clip"));
        }
        if [width, height]
            .iter()
            .any(|&side| !(2..=4096).contains(&side) || side % 2 != 0)
        {
            return Err(render_error(
                "Width and height must be even and in [2, 4096]",
            ));
        }
        if target.extension().and_then(|ext| ext.to_str()) != Some("mp4") {
            return Err(render_error("Use an .mp4 output filename"));
        }
        let parent = target
            .parent()
            .filter(|parent| !parent.as_os_str().is_empty())
            .unwrap_or(Path::new("."));
        let target = parent
            .canonicalize()
            .map_err(|error| render_error(error.to_string()))?
            .join(
                target
                    .file_name()
                    .ok_or_else(|| render_error("Missing output filename"))?,
            );
        if target.symlink_metadata().is_ok() {
            return Err(render_error("Output already exists"));
        }

        let mut job = RenderJob::new(fps);
        let mut previous = None;
        for (index, (video, span)) in timeline.video_spans().enumerate() {
            let media = &timeline.media()[&video.clip.media];
            let input = job.add_input(media)?;
            let stream = media.video_stream.expect("validated video clip");
            let FrameRange { start, end } = video.clip.source;
            let rate = job.rate();
            let timebase = job.timebase();
            let saturation = video
                .saturation
                .map_or_else(String::new, |amount| format!(",hue=s={amount}"));
            write!(job.graph, "[{input}:{stream}]setpts=PTS-STARTPTS,fps={rate}:start_time=0:eof_action=pass,trim=start_frame={start}:end_frame={end},scale={width}:{height}:force_original_aspect_ratio=decrease:force_divisible_by=2,pad={width}:{height}:(ow-iw)/2:(oh-ih)/2,setsar=1,format=yuv444p{saturation},settb={timebase},setpts=N[v{index}];", saturation = saturation).unwrap();
            let mut video_label = format!("v{index}");
            if let Some(left) = previous {
                let transition = video.dissolve_in;
                video_label = format!("composite{index}");
                let join = if transition == 0 {
                    "concat=n=2:v=1:a=0".into()
                } else {
                    format!(
                        "xfade=transition=fade:duration={}:offset={}",
                        job.seconds(transition),
                        job.seconds(span.start)
                    )
                };
                write!(
                    job.graph,
                    "[{left}][v{index}]{join},settb={timebase},setpts=N[{video_label}];"
                )
                .unwrap();
            }
            previous = Some(video_label);
            let outgoing = timeline
                .video()
                .get(index + 1)
                .map_or(0, |next| next.dissolve_in);
            job.add_audio(media, input, &video.clip, span, video.dissolve_in, outgoing);
        }

        for audio in timeline.audio().iter().filter(|audio| audio.at < duration) {
            let media = &timeline.media()[&audio.clip.media];
            let input = job.add_input(media)?;
            let span = FrameRange {
                start: audio.at,
                end: (audio.at + audio.clip.source.duration()).min(duration),
            };
            job.add_audio(media, input, &audio.clip, span, 0, 0);
        }
        let samples = fps.units_at(duration, AUDIO_RATE);
        write!(
            job.graph,
            "anullsrc=r={AUDIO_RATE}:cl=stereo,atrim=end_sample={samples}[silence];[silence]"
        )
        .unwrap();
        for label in &job.audio {
            write!(job.graph, "[{label}]").unwrap();
        }
        write!(
            job.graph,
            "amix=inputs={}:duration=first:normalize=0,alimiter=limit=0.95:level=0:latency=1[aout]",
            job.audio.len() + 1
        )
        .unwrap();

        // Write a private sibling file, then publish without replacing any existing path.
        let file = Builder::new()
            .prefix(".kiyoedit-")
            .tempfile_in(target.parent().unwrap())
            .map_err(|error| render_error(error.to_string()))?;
        let output_url = file_url(file.path()).map_err(|error| render_error(error.message))?;
        let graph_file = Builder::new()
            .prefix(".kiyoedit-graph-")
            .tempfile()
            .map_err(|error| render_error(error.to_string()))?;
        fs::write(graph_file.path(), &job.graph)
            .map_err(|error| render_error(error.to_string()))?;
        let graph_path = graph_file
            .path()
            .to_str()
            .ok_or_else(|| render_error("Use a UTF-8 temporary directory"))?;
        let output = job
            .command
            .args([
                "-/filter_complex",
                graph_path,
                "-map",
                &format!("[{}]", previous.unwrap()),
                "-map",
                "[aout]",
                "-fps_mode",
                "passthrough",
                "-c:v",
                "libx264",
                "-pix_fmt",
                "yuv420p",
                "-c:a",
                "aac",
                "-movie_timescale",
                &AUDIO_RATE.to_string(),
                "-movflags",
                "+faststart",
                "-f",
                "mp4",
                "-y",
                &output_url,
            ])
            .output()
            .map_err(|error| render_error(format!("Unable to run ffmpeg: {error}")))?;
        if !output.status.success() {
            return Err(render_error(format!(
                "ffmpeg failed: {}",
                diagnostics(&output.stderr)
            )));
        }
        let actual = probe(file.path()).map_err(|error| render_error(error.message))?;
        let video_ok = actual.streams.iter().any(|stream| {
            stream.codec_type == "video"
                && stream.nb_frames.as_deref().and_then(|n| n.parse().ok()) == Some(duration)
                && stream.duration().is_ok_and(|(n, d)| {
                    n * i128::from(fps.numerator)
                        == i128::from(duration) * i128::from(fps.denominator) * d
                })
        });
        let audio_ok = actual.streams.iter().any(|stream| {
            stream.codec_type == "audio"
                && stream.duration().is_ok_and(|(n, d)| {
                    (n * i128::from(AUDIO_RATE) - i128::from(samples) * d).abs() <= d
                })
        });
        if !video_ok || !audio_ok {
            return Err(render_error(
                "Encoded streams did not match the expected timeline",
            ));
        }
        file.persist_noclobber(&target)
            .map_err(|error| render_error(error.to_string()))?;
        Ok(())
    }
}

struct RenderJob {
    fps: FrameRate,
    command: Command,
    inputs: usize,
    graph: String,
    audio: Vec<String>,
}

impl RenderJob {
    fn new(fps: FrameRate) -> Self {
        let mut command = Command::new("ffmpeg");
        command.args([
            "-hide_banner",
            "-loglevel",
            "error",
            "-nostdin",
            "-xerror",
            "-filter_complex_threads",
            "1",
        ]);
        Self {
            fps,
            command,
            inputs: 0,
            graph: String::new(),
            audio: Vec::new(),
        }
    }

    fn timebase(&self) -> String {
        format!("{}/{}", self.fps.denominator, self.fps.numerator)
    }

    fn rate(&self) -> String {
        format!("{}/{}", self.fps.numerator, self.fps.denominator)
    }

    fn seconds(&self, frames: u64) -> String {
        let micros = self.fps.units_at(frames, 1_000_000);
        format!("{}.{:06}", micros / 1_000_000, micros % 1_000_000)
    }

    fn add_input(&mut self, media: &Media) -> Result<usize> {
        let path =
            local_file(Path::new(&media.path)).map_err(|error| render_error(error.message))?;
        self.command.args([
            "-threads",
            "1",
            "-protocol_whitelist",
            "file",
            "-format_whitelist",
            INPUT_FORMATS,
            "-i",
            &file_url(&path)?,
        ]);
        let index = self.inputs;
        self.inputs += 1;
        Ok(index)
    }

    fn add_audio(
        &mut self,
        media: &Media,
        input: usize,
        clip: &Clip,
        span: FrameRange,
        fade_in: u64,
        fade_out: u64,
    ) {
        let Some(stream) = media.audio_stream else {
            return;
        };
        if clip.gain == 0.0 {
            return;
        }

        let fps = self.fps;
        let samples = |frame| fps.units_at(frame, AUDIO_RATE);
        let source_start = samples(clip.source.start) as i64;
        let timeline_start = samples(span.start);
        let timeline_end = samples(span.end);
        let len = timeline_end - timeline_start;
        let relative_start = source_start - media.audio_offset_samples;
        let leading_silence = relative_start.saturating_neg().max(0) as u64;
        if leading_silence >= len {
            return;
        }
        let trim_start = relative_start.max(0) as u64;
        let trim_end = trim_start + len - leading_silence;
        let label = format!("audio{}", self.audio.len());
        write!(self.graph, "[{input}:{stream}]aresample={AUDIO_RATE},aformat=sample_fmts=fltp:channel_layouts=stereo,apad=whole_len={trim_end},atrim=start_sample={trim_start}:end_sample={trim_end},asetpts=N/SR/TB").unwrap();
        self.prepend_silence(leading_silence, &format!("{label}source"));
        write!(self.graph, ",volume={}", clip.gain).unwrap();
        if fade_in > 0 {
            write!(
                self.graph,
                ",afade=t=in:ss=0:ns={}",
                samples(span.start + fade_in) - timeline_start
            )
            .unwrap();
        }
        if fade_out > 0 {
            let fade_start = samples(span.end - fade_out);
            write!(
                self.graph,
                ",afade=t=out:ss={}:ns={}",
                fade_start - timeline_start,
                timeline_end - fade_start
            )
            .unwrap();
        }
        self.prepend_silence(timeline_start, &format!("{label}timeline"));
        write!(self.graph, "[{label}];").unwrap();
        self.audio.push(label);
    }

    // Stream generated silence so a late placement does not allocate a delay buffer.
    fn prepend_silence(&mut self, samples: u64, label: &str) {
        if samples > 0 {
            write!(self.graph, "[{label}clip];anullsrc=r={AUDIO_RATE}:cl=stereo,atrim=end_sample={samples}[{label}silence];[{label}silence][{label}clip]concat=n=2:v=0:a=1,asetpts=N/SR/TB").unwrap();
        }
    }
}

fn probe(path: &Path) -> Result<Probe> {
    let output = Command::new("ffprobe")
        .args([
            "-v",
            "error",
            "-protocol_whitelist",
            "file",
            "-format_whitelist",
            INPUT_FORMATS,
            "-show_streams",
            "-of",
            "json",
            "-i",
            &file_url(path)?,
        ])
        .output()
        .map_err(|error| media_error(format!("Unable to run ffprobe: {error}")))?;
    if !output.status.success() {
        return Err(media_error(format!(
            "ffprobe failed: {}",
            diagnostics(&output.stderr)
        )));
    }
    serde_json::from_slice(&output.stdout).map_err(|error| media_error(error.to_string()))
}

fn local_file(path: &Path) -> Result<std::path::PathBuf> {
    let path = path
        .canonicalize()
        .map_err(|error| media_error(error.to_string()))?;
    if !path.is_file() {
        return Err(media_error("Media path must be a regular local file"));
    }
    Ok(path)
}

fn file_url(path: &Path) -> Result<String> {
    path.to_str()
        .map(|path| format!("file:{path}"))
        .ok_or_else(|| media_error("Use a UTF-8 path"))
}

fn diagnostics(bytes: &[u8]) -> String {
    String::from_utf8_lossy(&bytes[..bytes.len().min(4096)])
        .trim()
        .to_owned()
}

fn render_error(message: impl Into<String>) -> Error {
    Error::new("render_failed", message)
}
fn media_error(message: impl Into<String>) -> Error {
    Error::new("media_error", message)
}
