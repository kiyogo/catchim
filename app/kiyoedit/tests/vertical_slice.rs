mod support;

use serde_json::{json, Value};
use std::{f64::consts::TAU, fs, path::Path, process::Command};
use support::{ffmpeg, make_video, Client};

#[test]
fn vecp_edits_replays_and_exports_real_video() {
    let demo_dir = std::env::var_os("KIYOEDIT_DEMO_OUT")
        .map(|path| fs::canonicalize(path).expect("Pass an existing empty directory"));
    let temp = tempfile::tempdir().unwrap();
    let dir = demo_dir.as_deref().unwrap_or_else(|| temp.path());
    assert!(
        fs::read_dir(dir).unwrap().next().is_none(),
        "Demo directory must be empty"
    );
    let red = dir.join("red one.mp4");
    let blue = dir.join("blue's two.mp4");
    let music = dir.join("music.wav");
    let output = dir.join("output.mp4");
    make_video(&red, "red", 440, true);
    make_video(&blue, "blue", 660, false);
    ffmpeg(&[
        "-f",
        "lavfi",
        "-i",
        "sine=frequency=880:sample_rate=48000:duration=4",
        music.to_str().unwrap(),
    ]);
    let sources = [&red, &blue, &music];
    let originals: Vec<_> = sources.iter().map(|path| fs::read(path).unwrap()).collect();

    let mut client = Client::start();
    let capabilities = client.call(json!({"type": "capabilities"}));
    assert_eq!(capabilities["export"]["format"], "mp4");
    let wrong_version = client
        .send(json!({"protocol": "VECP", "version": "1.0", "request": {"type": "capabilities"}}));
    assert_eq!(wrong_version["error"]["code"], "unsupported_version");
    client
        .call(json!({"type": "project.create", "fps": {"numerator": 30000, "denominator": 1001}}));
    let batch = json!({
        "type": "actions.apply", "expected_revision": 0,
        "actions": [
            {"type": "media.import", "id": "a", "source": {"path": red}},
            {"type": "media.import", "id": "b", "source": {"path": blue}},
            {"type": "media.import", "id": "music", "source": {"path": music}},
            {"type": "timeline.append", "id": "first", "media": "a", "source": {"start": 0, "end": 84}},
            {"type": "timeline.split", "clip": "first", "at": 60, "right": "merge-me"},
            {"type": "timeline.merge", "left": "first", "right": "merge-me"},
            {"type": "timeline.split", "clip": "first", "at": 66, "right": "tail"},
            {"type": "timeline.trim", "clip": "first", "source": {"start": 18, "end": 66}},
            {"type": "timeline.trim", "clip": "tail", "source": {"start": 72, "end": 84}},
            {"type": "timeline.append", "id": "second", "media": "b", "source": {"start": 12, "end": 72}},
            {"type": "effect.apply", "clip": "second", "effect": {"id": "color.saturation", "amount": 0}},
            {"type": "transition.set", "right": "second", "frames": 6},
            {"type": "audio.add", "id": "music-bed", "media": "music", "source": {"start": 0, "end": 108}, "at": 6},
            {"type": "audio.mix", "clip": "music-bed", "gain": 0.4},
            {"type": "audio.mix", "clip": "second", "gain": 0.6}
        ]
    });
    client.call(batch.clone());
    let inspect = json!({"type": "timeline.inspect"});
    let snapshot = client.call(inspect.clone());
    assert_eq!(snapshot["duration_frames"], 114);
    assert_eq!(
        snapshot["video_spans"],
        json!([
            {"clip": "first", "timeline": {"start": 0, "end": 48}},
            {"clip": "tail", "timeline": {"start": 48, "end": 60}},
            {"clip": "second", "timeline": {"start": 54, "end": 114}}
        ])
    );
    assert_eq!(
        snapshot["timeline"]["video"][0]["source"],
        json!({"start": 18, "end": 66})
    );
    assert_eq!(client.exchange(batch)["error"]["code"], "revision_conflict");

    let failure = client.exchange(
        json!({"type": "actions.apply", "expected_revision": 1, "actions": [
            {"type": "audio.mix", "clip": "music-bed", "gain": 2},
            {"type": "timeline.trim", "clip": "tail", "source": {"start": 72, "end": 76}}
        ]}),
    );
    assert_eq!(failure["error"]["action_index"], 1);
    assert_eq!(failure["revision"], 1);
    assert_eq!(client.call(inspect.clone()), snapshot);

    client.call(json!({"type": "history.undo", "expected_revision": 1}));
    assert_eq!(client.call(inspect.clone())["duration_frames"], 0);
    client.call(json!({"type": "history.redo", "expected_revision": 2}));
    assert_eq!(client.call(inspect.clone()), snapshot);
    let events = client.call(json!({"type": "history.events"}));
    assert_eq!(events["recording"]["events"].as_array().unwrap().len(), 3);
    let mut replay = Client::start();
    replay.call(json!({"type": "history.replay", "recording": events["recording"]}));
    assert_eq!(replay.call(inspect), snapshot);

    let export = json!({"type": "export.video", "expected_revision": 3, "path": output, "width": 96, "height": 64});
    assert_eq!(replay.call(export.clone())["duration_frames"], 114);
    let rendered = fs::read(&output).unwrap();
    assert_eq!(replay.exchange(export)["error"]["code"], "render_failed");
    assert_eq!(fs::read(&output).unwrap(), rendered);
    for (path, bytes) in sources.iter().zip(originals) {
        assert_eq!(fs::read(path).unwrap(), bytes);
    }

    check_streams(&output);
    check_video(&output);
    check_audio(&output);

    if let Some(destination) = demo_dir {
        write_json(&destination.join("recording.json"), &events["recording"]);
        write_json(&destination.join("timeline.json"), &snapshot);
    }
}

fn write_json(path: &Path, value: &Value) {
    serde_json::to_writer_pretty(fs::File::create_new(path).unwrap(), value).unwrap();
}

fn check_streams(path: &Path) {
    let output = Command::new("ffprobe")
        .args([
            "-v",
            "error",
            "-show_streams",
            "-of",
            "json",
            path.to_str().unwrap(),
        ])
        .output()
        .unwrap();
    assert!(output.status.success());
    let probe: Value = serde_json::from_slice(&output.stdout).unwrap();
    let streams = probe["streams"].as_array().unwrap();
    assert_eq!(streams.len(), 2);
    assert_eq!(streams[0]["codec_name"], "h264");
    assert_eq!(streams[0]["nb_frames"], "114");
    assert_eq!(streams[0]["avg_frame_rate"], "30000/1001");
    assert_eq!(streams[1]["codec_name"], "aac");
    assert_eq!(streams[1]["sample_rate"], "48000");
    for stream in streams {
        let duration: f64 = stream["duration"].as_str().unwrap().parse().unwrap();
        assert!((duration - 3.8038).abs() < 0.003, "{stream}");
    }
}

fn check_video(path: &Path) {
    let rgb = ffmpeg(&[
        "-i",
        path.to_str().unwrap(),
        "-an",
        "-pix_fmt",
        "rgb24",
        "-f",
        "rawvideo",
        "pipe:1",
    ]);
    let pixel = |frame: usize| {
        let index = 3 * (frame * 96 * 64 + 32 * 96 + 48);
        &rgb[index..index + 3]
    };
    let first = pixel(3);
    assert!(
        first[0] > 220 && first[1] < 25 && first[2] < 25,
        "{first:?}"
    );
    let transition = pixel(57);
    assert!(
        (90..175).contains(&transition[0]) && transition[2] > 5,
        "{transition:?}"
    );
    let gray = pixel(70);
    assert!(
        (15..80).contains(&gray[0])
            && gray[0].abs_diff(gray[1]) < 5
            && gray[0].abs_diff(gray[2]) < 5,
        "{gray:?}"
    );
}

fn decode_audio(path: &Path) -> Vec<f64> {
    let raw = ffmpeg(&[
        "-i",
        path.to_str().unwrap(),
        "-vn",
        "-ac",
        "1",
        "-f",
        "f32le",
        "pipe:1",
    ]);
    let (samples, remainder) = raw.as_chunks::<4>();
    assert!(remainder.is_empty());
    samples
        .iter()
        .map(|&bytes| f64::from(f32::from_le_bytes(bytes)))
        .collect()
}

fn check_audio(path: &Path) {
    let pcm = decode_audio(path);
    let amplitude = |start: usize, frequency: f64| {
        let (sin, cos) =
            pcm[start..start + 4800]
                .iter()
                .enumerate()
                .fold((0., 0.), |(sin, cos), (i, value)| {
                    let angle = TAU * frequency * i as f64 / 48_000.;
                    (sin + angle.sin() * value, cos + angle.cos() * value)
                });
        sin.hypot(cos) / 2400.
    };
    assert!(amplitude(2400, 880.) < 0.004);
    assert!(amplitude(24_000, 440.) > 0.07);
    assert!((0.028..0.065).contains(&amplitude(24_000, 880.)));
    assert!(amplitude(120_000, 440.) < 0.004);
    assert!((0.045..0.095).contains(&amplitude(120_000, 660.)));
    assert!((0.028..0.065).contains(&amplitude(120_000, 880.)));
}

#[test]
fn export_preserves_delayed_source_audio_and_keeps_failed_output_private() {
    let dir = tempfile::tempdir().unwrap();
    let video = dir.path().join("offset.mp4");
    let mov = video.to_str().unwrap();
    let output = dir.path().join("output.mp4");
    ffmpeg(&[
        "-f",
        "lavfi",
        "-i",
        "color=c=red:s=96x64:r=30:d=2",
        "-itsoffset",
        "0.4",
        "-f",
        "lavfi",
        "-i",
        "sine=frequency=440:sample_rate=48000:duration=1",
        "-c:v",
        "libx264",
        "-threads",
        "1",
        "-c:a",
        "aac",
        mov,
    ]);
    let mut client = Client::start();
    client.call(json!({"type": "project.create", "fps": {"numerator": 30, "denominator": 1}}));
    let playlist = dir.path().join("playlist.m3u8");
    fs::write(
        &playlist,
        format!("#EXTM3U\n#EXT-X-TARGETDURATION:2\n#EXTINF:2.0,\n{mov}\n#EXT-X-ENDLIST\n"),
    )
    .unwrap();
    let rejected = client.exchange(json!({
        "type": "actions.apply", "expected_revision": 0,
        "actions": [{"type": "media.import", "id": "playlist", "source": {"path": playlist}}]
    }));
    assert_eq!(rejected["error"]["code"], "media_error");
    assert_eq!(rejected["revision"], 0);

    client.call(json!({
        "type": "actions.apply", "expected_revision": 0,
        "actions": [
            {"type": "media.import", "id": "offset", "source": {"path": video}},
            {"type": "timeline.append", "id": "main", "media": "offset", "source": {"start": 0, "end": 60}}
        ]
    }));
    let export = json!({"type": "export.video", "expected_revision": 1, "path": output, "width": 96, "height": 64});
    client.call(export.clone());
    let pcm = decode_audio(&output);
    assert!(pcm[4000..16000].iter().all(|sample| sample.abs() < 0.004));
    assert!(pcm[24000..32000].iter().any(|sample| sample.abs() > 0.07));
    assert!(pcm[80000..90000].iter().all(|sample| sample.abs() < 0.004));

    // A media reference whose file changed must not publish a shorter render.
    ffmpeg(&[
        "-y",
        "-f",
        "lavfi",
        "-i",
        "color=c=red:s=96x64:r=30:d=1",
        "-f",
        "lavfi",
        "-i",
        "sine=frequency=440:sample_rate=48000:duration=1",
        "-c:v",
        "libx264",
        "-threads",
        "1",
        "-c:a",
        "aac",
        mov,
    ]);
    let failed_output = dir.path().join("failed.mp4");
    let mut request = export;
    request["path"] = json!(failed_output);
    let error = client.exchange(request);
    assert_eq!(error["error"]["code"], "render_failed");
    assert_eq!(error["revision"], 1);
    assert!(!failed_output.exists());
    assert!(!fs::read_dir(dir.path()).unwrap().any(|entry| entry
        .unwrap()
        .file_name()
        .to_string_lossy()
        .starts_with(".kiyoedit-")));
}
