# KiyoEdit Core

KiyoEdit Core is the Rust protocol and timeline runtime for the native desktop editor. Its headless `kiyoedit` executable accepts VECP 0.1 over stdin and returns observations, action acknowledgements and structured errors on stdout. The command caller supplies editing decisions. See the [VECP 0.1 specification](protocols/vecp/v0.1/spec.md) for action semantics and conformance rules.

The headless runtime has its own project state and render path. The native Qt adapter below controls the open desktop project through the editor’s own timeline and history. The desktop can record Keep, Split and Trim examples for the [learned editing policy](training/README.md).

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

## Control the native Qt timeline

Build the desktop binary and its regression tests from the repository root using a native Qt 6 SDK with development files for Core, Gui, Widgets, Svg, OpenGL and Network. Set CMake's `CMAKE_PREFIX_PATH` to the SDK if it is installed outside the system search paths.

```sh
cmake -S app -B /path/to/build
cmake --build /path/to/build --target catchim_app catchim_tests catchim_vecp_regression
ctest --test-dir /path/to/build -R '^Catchim(CoreTests|VecpDesktop|VecpExport)$' --output-on-failure
```

On Linux, install the development packages for libavformat, libavcodec, libavutil, libswscale and libswresample to enable native media decoding. For VECP MP4 export, put FFmpeg with libx264 and AAC support and ffprobe on PATH. `CatchimVecpExport` is registered when a native video and audio decoder is built.

Launch the native `Catchim` executable with `--vecp` to enable a private local socket for the current desktop session. Open a project in Catchim, connect to the address printed after `VECP_SOCKET=`, and send VECP JSON Lines. The app uses a Unix-domain socket on Unix and a named pipe on Windows. It accepts one same-user connection at a time.

Send `capabilities` and `timeline.inspect` to get the supported subset, project frame rate, active-scene tracks and clip IDs. Then send an `actions.apply` request with the observed `revision`. Use a video clip ID from the observation, a frame offset inside that clip, and an unused right clip ID.

```json
{"protocol":"VECP","version":"0.1","request":{"type":"timeline.inspect"}}
{"protocol":"VECP","version":"0.1","request":{"type":"actions.apply","expected_revision":3,"actions":[{"type":"timeline.split","clip":"existing-clip-id","at":45,"right":"split-right"}]}}
```

The editor paints the split through its usual timeline callbacks. Use the app's Undo shortcut to restore the original clip. Undo, redo, scene changes and UI edits invalidate earlier desktop revisions. Reinspect after reconnecting. Capability negotiation and the request envelope are shared with the headless runtime. The desktop adapter groups Split and Trim edits on different clips into one Undo step and exposes native tracks and clip timing in 120,000 ticks per second. It currently accepts forward, 1× video without keyframes. Desktop Trim shrinks a clip in place, preserving other clips’ positions. Headless recording replay into Qt remains a separate milestone.

To exercise the socket with a generated MP4, widget selection, the actual Undo shortcut and manual Split, run `ctest --test-dir <native-build-dir> -R '^CatchimVecpDesktop$' --output-on-failure` after building the `catchim_vecp_regression` target in a native Qt build. FFmpeg must be on PATH.


### Export the active desktop scene

Send `export.video` with the current revision, a new MP4 path and even output dimensions. For example:

```json
{"protocol":"VECP","version":"0.1","request":{"type":"export.video","expected_revision":4,"path":"/tmp/new-edit.mp4","width":1280,"height":720}}
```

The socket replies after the Qt worker renders, encodes and verifies the file. The export uses the active scene at the requested revision. You can keep editing while it runs. The result's `source_revision` is the exported revision and the envelope's `revision` is the current desktop revision. Cancel by disconnecting. The destination must support hard links so publication never replaces an existing file.
