# KiyoEdit Core

KiyoEdit Core is the Rust protocol and timeline runtime for the native desktop editor. Its headless `kiyoedit` executable accepts VECP 0.1 over stdin and returns observations, action acknowledgements and structured errors on stdout. The command caller supplies editing decisions. See the [VECP 0.1 specification](protocols/vecp/v0.1/spec.md) for action semantics and conformance rules.

The Qt application and its existing project format are separate from this headless entry point. This milestone covers the runtime and render path. Qt timeline integration, capture of human edits, vision, inference and model training are later milestones.

## Build and test

From `app/kiyoedit`, use Rust 1.88 or newer. Put `ffmpeg` and `ffprobe` on PATH. FFmpeg needs script-file option support (`-/filter_complex`), the filters used by the renderer, libx264 and the AAC encoder. The integration suite requires both executables and fails when either is missing.

```sh
cargo build --locked --release
cargo test --locked
```

The demo runs the same integration test with two generated videos, their original audio and a separate generated music track. It retains the inputs, output, timeline snapshot and replayable recording in an empty directory.

```sh
mkdir kiyoedit-demo
KIYOEDIT_DEMO_OUT="$PWD/kiyoedit-demo" cargo test --locked --test vertical_slice vecp_edits_replays_and_exports_real_video
ffprobe -v error -show_streams kiyoedit-demo/output.mp4
```

To replay the recorded edit in a fresh process and render another MP4, run the following from `app/kiyoedit` with `jq` installed. The recording references the fixture files by absolute path. Keep the inputs at those paths when replaying.

```sh
{
  jq -c '{protocol:"VECP",version:"0.1",request:{type:"history.replay",recording:.}}' kiyoedit-demo/recording.json
  printf '%s\n' '{"protocol":"VECP","version":"0.1","request":{"type":"timeline.inspect"}}'
  printf '%s\n' '{"protocol":"VECP","version":"0.1","request":{"type":"export.video","expected_revision":3,"path":"kiyoedit-demo/replayed.mp4","width":96,"height":64}}'
} | target/release/kiyoedit
```

Each command returns one JSON line. Check the response's `error` field and current revision before sending dependent requests.

## Current limits

- One sequence with a primary video track and overlapping audio placements. Video defines export length. The supported visual effect is saturation and the supported transition is dissolve.
- Import selects the first video stream excluding attached artwork and the first audio stream. Inputs need a supported local container and a primary stream with a known duration. Keep the referenced files stable. Recordings contain paths and metadata without the media bytes or content hashes.
- Undo keeps one timeline snapshot per committed edit batch. The renderer opens an input per placed clip and decodes from the beginning to normalize frame timing. Both are appropriate for small projects. Large histories, long media, proxy rendering and GPU throughput still need profiling and dedicated work.
- The FFmpeg adapter publishes verified H.264/AAC MP4 files to new paths. C++/Qt integration, existing project import and MLT are outside the current adapter.
