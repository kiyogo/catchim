use serde::{Deserialize, Serialize};
use std::{collections::BTreeMap, sync::Arc};

pub const VERSION: &str = "0.1";
pub const MAX_BATCH: usize = 256;
pub const AUDIO_RATE: u32 = 48_000;
pub const MAX_FRAMES: u64 = 1_000_000_000;

#[derive(Debug, Serialize)]
pub struct Error {
    pub code: &'static str,
    pub message: String,
    #[serde(skip_serializing_if = "Option::is_none")]
    pub action_index: Option<usize>,
}

impl Error {
    pub fn new(code: &'static str, message: impl Into<String>) -> Self {
        Self {
            code,
            message: message.into(),
            action_index: None,
        }
    }

    pub fn at(mut self, index: usize) -> Self {
        self.action_index = Some(index);
        self
    }
}

pub type Result<T> = std::result::Result<T, Error>;

fn invalid(message: impl Into<String>) -> Error {
    Error::new("invalid_action", message)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct FrameRate {
    pub numerator: u32,
    pub denominator: u32,
}

impl FrameRate {
    pub fn validate(self) -> Result<()> {
        let Self {
            numerator,
            denominator,
        } = self;
        if denominator == 0
            || numerator < denominator
            || numerator > 1_000_000
            || u64::from(numerator) > 240 * u64::from(denominator)
        {
            return Err(Error::new(
                "invalid_timebase",
                "FPS must be in [1, 240] with a numerator at most 1000000",
            ));
        }
        Ok(())
    }

    // Round absolute boundaries so adjacent clips share the same audio sample.
    pub fn units_at(self, frame: u64, units_per_second: u32) -> u64 {
        let units = u128::from(frame) * u128::from(self.denominator) * u128::from(units_per_second);
        ((units + u128::from(self.numerator / 2)) / u128::from(self.numerator)) as u64
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct FrameRange {
    pub start: u64,
    pub end: u64,
}

impl FrameRange {
    pub fn duration(self) -> u64 {
        self.end - self.start
    }
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Media {
    pub path: String,
    pub source_frames: u64,
    pub video_stream: Option<u32>,
    pub audio_stream: Option<u32>,
    pub audio_offset_samples: i64,
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(tag = "id", deny_unknown_fields)]
pub enum Effect {
    #[serde(rename = "color.saturation")]
    Saturation { amount: f64 },
}

#[derive(Clone, Debug, PartialEq, Serialize, Deserialize)]
#[serde(tag = "type", deny_unknown_fields)]
pub enum Action<M = Media> {
    #[serde(rename = "media.import")]
    Import { id: String, source: M },
    #[serde(rename = "timeline.append")]
    Append {
        id: String,
        media: String,
        source: FrameRange,
    },
    #[serde(rename = "timeline.split")]
    Split {
        clip: String,
        at: u64,
        right: String,
    },
    #[serde(rename = "timeline.trim")]
    Trim { clip: String, source: FrameRange },
    #[serde(rename = "timeline.merge")]
    Merge { left: String, right: String },
    #[serde(rename = "transition.set")]
    Transition { right: String, frames: u64 },
    #[serde(rename = "effect.apply")]
    ApplyEffect { clip: String, effect: Effect },
    #[serde(rename = "audio.add")]
    AddAudio {
        id: String,
        media: String,
        source: FrameRange,
        at: u64,
    },
    #[serde(rename = "audio.mix")]
    Mix { clip: String, gain: f64 },
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct Clip {
    pub media: String,
    pub source: FrameRange,
    pub gain: f64,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct VideoClip {
    pub id: String,
    #[serde(flatten)]
    pub clip: Clip,
    pub saturation: Option<f64>,
    pub dissolve_in: u64,
}

#[derive(Clone, Debug, PartialEq, Serialize)]
pub struct AudioClip {
    pub id: String,
    #[serde(flatten)]
    pub clip: Clip,
    pub at: u64,
}

#[derive(Clone, Debug, Default, PartialEq, Serialize)]
pub struct Timeline {
    media: BTreeMap<String, Media>,
    video: Vec<VideoClip>,
    audio: Vec<AudioClip>,
}

impl Timeline {
    pub fn media(&self) -> &BTreeMap<String, Media> {
        &self.media
    }
    pub fn video(&self) -> &[VideoClip] {
        &self.video
    }
    pub fn audio(&self) -> &[AudioClip] {
        &self.audio
    }

    pub fn video_spans(&self) -> impl Iterator<Item = (&VideoClip, FrameRange)> {
        self.video.iter().scan(0, |end, video| {
            let start = *end - video.dissolve_in;
            *end = start + video.clip.source.duration();
            Some((video, FrameRange { start, end: *end }))
        })
    }

    pub fn duration(&self) -> u64 {
        self.video_spans().last().map_or(0, |(_, span)| span.end)
    }

    fn video_index(&self, id: &str) -> Result<usize> {
        self.video
            .iter()
            .position(|video| video.id == id)
            .ok_or_else(|| Error::new("not_found", format!("Unknown video clip {id}")))
    }

    fn new_clip_id(&self, id: &str) -> Result<()> {
        validate_id(id)?;
        if self.video.iter().any(|clip| clip.id == id)
            || self.audio.iter().any(|clip| clip.id == id)
        {
            return Err(invalid(format!("Clip ID {id} already exists")));
        }
        Ok(())
    }

    fn source(&self, id: &str, source: FrameRange) -> Result<&Media> {
        let media = self
            .media
            .get(id)
            .ok_or_else(|| Error::new("not_found", format!("Unknown media {id}")))?;
        if source.start >= source.end || source.end > media.source_frames {
            return Err(invalid(
                "Source range must be nonempty and inside the selected media stream",
            ));
        }
        Ok(media)
    }

    fn apply(&mut self, action: &Action) -> Result<()> {
        match action {
            Action::Import { id, source } => {
                validate_id(id)?;
                if self.media.contains_key(id) {
                    return Err(invalid(format!("Media ID {id} already exists")));
                }
                if source.path.is_empty()
                    || !(1..=MAX_FRAMES).contains(&source.source_frames)
                    || (source.video_stream.is_none() && source.audio_stream.is_none())
                    || source.video_stream.is_some() && source.video_stream == source.audio_stream
                    || source.audio_offset_samples.unsigned_abs()
                        > MAX_FRAMES * u64::from(AUDIO_RATE)
                {
                    return Err(invalid("Invalid media metadata"));
                }
                self.media.insert(id.clone(), source.clone());
            }
            Action::Append { id, media, source } => {
                self.new_clip_id(id)?;
                if self.source(media, *source)?.video_stream.is_none() {
                    return Err(invalid("Video clip requires a video stream"));
                }
                self.video.push(VideoClip {
                    id: id.clone(),
                    clip: Clip {
                        media: media.clone(),
                        source: *source,
                        gain: 1.0,
                    },
                    saturation: None,
                    dissolve_in: 0,
                });
            }
            Action::Split { clip, at, right } => {
                self.new_clip_id(right)?;
                let index = self.video_index(clip)?;
                let left = &mut self.video[index];
                if *at == 0 || *at >= left.clip.source.duration() {
                    return Err(invalid("Split offset must be inside the clip"));
                }
                let mut second = left.clone();
                let point = left.clip.source.start + at;
                left.clip.source.end = point;
                second.id.clone_from(right);
                second.clip.source.start = point;
                second.dissolve_in = 0;
                self.video.insert(index + 1, second);
            }
            Action::Trim { clip, source } => {
                let index = self.video_index(clip)?;
                self.source(&self.video[index].clip.media, *source)?;
                self.video[index].clip.source = *source;
            }
            Action::Merge { left, right } => {
                let index = self.video_index(left)?;
                let left = &self.video[index];
                let right_clip = self
                    .video
                    .get(index + 1)
                    .filter(|video| video.id == *right)
                    .ok_or_else(|| invalid("Merge requires consecutive clips in timeline order"))?;
                if right_clip.dissolve_in != 0
                    || left.clip.media != right_clip.clip.media
                    || left.clip.source.end != right_clip.clip.source.start
                    || left.clip.gain != right_clip.clip.gain
                    || left.saturation != right_clip.saturation
                {
                    return Err(invalid("Merge requires contiguous footage with identical processing and a hard cut"));
                }
                self.video[index].clip.source.end = right_clip.clip.source.end;
                self.video.remove(index + 1);
            }
            Action::Transition { right, frames } => {
                let index = self.video_index(right)?;
                self.video[index].dissolve_in = *frames;
            }
            Action::ApplyEffect {
                clip,
                effect: Effect::Saturation { amount },
            } => {
                let index = self.video_index(clip)?;
                if !(0.0..=3.0).contains(amount) {
                    return Err(invalid("Saturation must be in [0, 3]"));
                }
                self.video[index].saturation = Some(*amount);
            }
            Action::AddAudio {
                id,
                media,
                source,
                at,
            } => {
                self.new_clip_id(id)?;
                let asset = self.source(media, *source)?;
                if asset.audio_stream.is_none() || asset.video_stream.is_some() {
                    return Err(invalid("Audio track requires an audio-only asset"));
                }
                if *at > MAX_FRAMES - source.duration() {
                    return Err(invalid("Audio placement exceeds the timeline frame limit"));
                }
                self.audio.push(AudioClip {
                    id: id.clone(),
                    clip: Clip {
                        media: media.clone(),
                        source: *source,
                        gain: 1.0,
                    },
                    at: *at,
                });
            }
            Action::Mix { clip, gain } => {
                if !(0.0..=4.0).contains(gain) {
                    return Err(invalid("Linear audio gain must be in [0, 4]"));
                }
                let clip = self
                    .video
                    .iter_mut()
                    .find(|entry| entry.id == *clip)
                    .map(|entry| &mut entry.clip)
                    .or_else(|| {
                        self.audio
                            .iter_mut()
                            .find(|entry| entry.id == *clip)
                            .map(|entry| &mut entry.clip)
                    })
                    .ok_or_else(|| Error::new("not_found", format!("Unknown clip {clip}")))?;
                if self.media[&clip.media].audio_stream.is_none() {
                    return Err(invalid("Clip has no audio stream"));
                }
                clip.gain = *gain;
            }
        }
        Ok(())
    }

    fn validate_video(&self) -> Result<()> {
        let mut incoming = 0;
        let mut total = 0;
        for (index, video) in self.video.iter().enumerate().rev() {
            let duration = video.clip.source.duration();
            let outgoing = incoming;
            incoming = video.dissolve_in;
            if (index == 0 && incoming != 0)
                || incoming >= duration
                || outgoing >= duration - incoming
            {
                return Err(invalid("A dissolve requires two adjacent clips with at least one unblended frame per clip"));
            }
            total += duration - incoming;
            if total > MAX_FRAMES {
                return Err(invalid("Video duration exceeds the timeline frame limit"));
            }
        }
        Ok(())
    }
}

fn validate_id(id: &str) -> Result<()> {
    if id.is_empty()
        || id.len() > 64
        || !id
            .bytes()
            .all(|b| b.is_ascii_alphanumeric() || b == b'_' || b == b'-')
    {
        return Err(invalid(
            "IDs require 1–64 ASCII letters, digits, underscores or hyphens",
        ));
    }
    Ok(())
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(tag = "type", rename_all = "snake_case", deny_unknown_fields)]
pub enum Change {
    Batch { actions: Vec<Action> },
    Undo,
    Redo,
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Event {
    pub revision: u64,
    pub change: Change,
}

#[derive(Debug, Serialize, Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Recording {
    pub protocol: String,
    pub version: String,
    pub fps: FrameRate,
    pub events: Vec<Event>,
}

pub struct Session {
    fps: FrameRate,
    timeline: Arc<Timeline>,
    undo: Vec<Arc<Timeline>>,
    redo: Vec<Arc<Timeline>>,
    events: Vec<Event>,
}

impl Session {
    pub fn new(fps: FrameRate) -> Result<Self> {
        fps.validate()?;
        Ok(Self {
            fps,
            timeline: Arc::default(),
            undo: Vec::new(),
            redo: Vec::new(),
            events: Vec::new(),
        })
    }

    pub fn fps(&self) -> FrameRate {
        self.fps
    }
    pub fn timeline(&self) -> &Timeline {
        &self.timeline
    }
    pub fn revision(&self) -> u64 {
        self.events.len() as u64
    }

    pub fn recording(&self) -> Recording {
        Recording {
            protocol: "VECP".into(),
            version: VERSION.into(),
            fps: self.fps,
            events: self.events.clone(),
        }
    }

    pub fn check_revision(&self, expected: u64) -> Result<()> {
        if expected != self.revision() {
            return Err(Error::new(
                "revision_conflict",
                format!(
                    "Expected revision {expected}, current revision {}",
                    self.revision()
                ),
            ));
        }
        Ok(())
    }

    pub fn apply(&mut self, expected: u64, change: Change) -> Result<u64> {
        self.check_revision(expected)?;
        match &change {
            Change::Batch { actions } => {
                if !(1..=MAX_BATCH).contains(&actions.len()) {
                    return Err(invalid(format!("Batch requires 1 to {MAX_BATCH} actions")));
                }
                let mut candidate = (*self.timeline).clone();
                for (index, action) in actions.iter().enumerate() {
                    candidate.apply(action).map_err(|error| error.at(index))?;
                    if matches!(
                        action,
                        Action::Append { .. }
                            | Action::Split { .. }
                            | Action::Trim { .. }
                            | Action::Merge { .. }
                            | Action::Transition { .. }
                    ) {
                        candidate
                            .validate_video()
                            .map_err(|error| error.at(index))?;
                    }
                }
                self.undo
                    .push(std::mem::replace(&mut self.timeline, Arc::new(candidate)));
                self.redo.clear();
            }
            Change::Undo => {
                let previous = self
                    .undo
                    .pop()
                    .ok_or_else(|| Error::new("empty_history", "Nothing to undo"))?;
                self.redo
                    .push(std::mem::replace(&mut self.timeline, previous));
            }
            Change::Redo => {
                let next = self
                    .redo
                    .pop()
                    .ok_or_else(|| Error::new("empty_history", "Nothing to redo"))?;
                self.undo.push(std::mem::replace(&mut self.timeline, next));
            }
        }
        let revision = self.revision() + 1;
        self.events.push(Event { revision, change });
        Ok(revision)
    }

    pub fn replay(recording: Recording) -> Result<Self> {
        check_version(&recording.protocol, &recording.version)?;
        let mut session = Self::new(recording.fps)?;
        for event in recording.events {
            if event.revision != session.revision() + 1 {
                return Err(Error::new(
                    "invalid_recording",
                    "Event revisions must be consecutive from 1",
                ));
            }
            session.apply(event.revision - 1, event.change)?;
        }
        Ok(session)
    }
}

pub fn check_version(protocol: &str, version: &str) -> Result<()> {
    if protocol != "VECP" || version != VERSION {
        return Err(Error::new(
            "unsupported_version",
            "Use protocol VECP and version 0.1",
        ));
    }
    Ok(())
}

#[cfg(test)]
mod tests;
