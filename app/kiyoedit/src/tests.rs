use crate::{Action, Change, FrameRange, FrameRate, Media, Session, AUDIO_RATE};

const FPS: FrameRate = FrameRate {
    numerator: 30_000,
    denominator: 1_001,
};

fn range(start: u64, end: u64) -> FrameRange {
    FrameRange { start, end }
}

fn batch(actions: Vec<Action>) -> Change {
    Change::Batch { actions }
}

fn append(id: &str, start: u64, end: u64) -> Action {
    Action::Append {
        id: id.into(),
        media: "asset".into(),
        source: range(start, end),
    }
}

fn session_with_media() -> Session {
    let mut session = Session::new(FPS).unwrap();
    session
        .apply(
            0,
            batch(vec![Action::Import {
                id: "asset".into(),
                source: Media {
                    path: "/linear.mp4".into(),
                    source_frames: 99,
                    video_stream: Some(0),
                    audio_stream: Some(1),
                    audio_offset_samples: 0,
                },
            }]),
        )
        .unwrap();
    session
}

#[test]
fn rational_time_rounds_absolute_sample_boundaries() {
    assert_eq!(FPS.units_at(30, AUDIO_RATE), 48_048);
    assert_eq!(FPS.units_at(1, AUDIO_RATE), 1602);
    assert_eq!(
        FPS.units_at(2, AUDIO_RATE) - FPS.units_at(1, AUDIO_RATE),
        1601
    );
    assert_eq!(FPS.units_at(1_000_000_000, AUDIO_RATE), 1_601_600_000_000);
    assert!(Session::new(FrameRate {
        numerator: 30,
        denominator: 0
    })
    .is_err());
    assert!(Session::new(FrameRate {
        numerator: 241,
        denominator: 1
    })
    .is_err());
}

#[test]
fn source_ranges_are_half_open_and_splits_are_interior() {
    let mut session = session_with_media();
    for (start, end) in [(7, 7), (8, 7), (98, 100)] {
        assert!(session
            .apply(1, batch(vec![append("part", start, end)]))
            .is_err());
    }
    session
        .apply(1, batch(vec![append("part", 9, 99)]))
        .unwrap();
    for at in [0, 90, 91] {
        assert!(session
            .apply(
                2,
                batch(vec![Action::Split {
                    clip: "part".into(),
                    at,
                    right: "right".into()
                }])
            )
            .is_err());
    }
    session
        .apply(
            2,
            batch(vec![Action::Split {
                clip: "part".into(),
                at: 1,
                right: "right".into(),
            }]),
        )
        .unwrap();
    assert_eq!(session.timeline().video()[0].clip.source, range(9, 10));
    assert_eq!(session.timeline().video()[1].clip.source, range(10, 99));
    assert_eq!(session.timeline().duration(), 90);
}

#[test]
fn dissolves_have_a_valid_boundary_and_cannot_overlap_each_other() {
    let mut session = session_with_media();
    session
        .apply(
            1,
            batch(vec![
                append("a", 0, 10),
                append("b", 10, 20),
                append("c", 20, 30),
            ]),
        )
        .unwrap();
    let transition = |right: &str, frames| Action::Transition {
        right: right.into(),
        frames,
    };
    assert!(session.apply(2, batch(vec![transition("a", 1)])).is_err());
    let error = session
        .apply(2, batch(vec![transition("b", 5), transition("c", 5)]))
        .unwrap_err();
    assert_eq!(error.action_index, Some(1));
    assert_eq!(session.revision(), 2);
    assert_eq!(session.timeline().duration(), 30);
    session
        .apply(2, batch(vec![transition("b", 5), transition("c", 4)]))
        .unwrap();
    let spans: Vec<_> = session
        .timeline()
        .video_spans()
        .map(|(_, span)| span)
        .collect();
    assert_eq!(spans, [range(0, 10), range(5, 15), range(11, 21)]);
}

#[test]
fn history_branches_keep_the_recording_and_clear_redo() {
    let mut session = session_with_media();
    session
        .apply(1, batch(vec![append("original", 0, 30)]))
        .unwrap();
    session.apply(2, Change::Undo).unwrap();
    session
        .apply(3, batch(vec![append("replacement", 1, 4)]))
        .unwrap();
    assert_eq!(
        session.apply(4, Change::Redo).unwrap_err().code,
        "empty_history"
    );
    assert_eq!(
        session.apply(3, Change::Undo).unwrap_err().code,
        "revision_conflict"
    );
    let recording = session.recording();
    assert_eq!(recording.events.len(), 4);
    let replayed =
        Session::replay(serde_json::from_slice(&serde_json::to_vec(&recording).unwrap()).unwrap())
            .unwrap();
    assert_eq!(replayed.revision(), 4);
    assert_eq!(replayed.timeline(), session.timeline());
    let mut recording = session.recording();
    recording.events.swap(1, 2);
    assert_eq!(
        Session::replay(recording).err().unwrap().code,
        "invalid_recording"
    );
}
