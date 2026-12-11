# VECP 0.1

VECP is the communication contract between editing clients, including future neural policies, and an editor runtime. This version defines local JSON transports and a reference single-sequence timeline. Capabilities describe the runtime's supported action vocabulary. Model training, model architecture, and external editor bridges have independent lifecycles.

## Transport

Use UTF-8 JSON Lines. The reference executable reads one object per line from stdin, processes requests serially and flushes one response line per request. EOF closes the process and its in-memory session. Request lines are at most 8 MiB including the newline. The runtime returns a structured error and closes the session on oversized lines. Unknown fields and action types are invalid in version 0.1. Time, dimensions, stream indices and revisions use JSON integers. Protocol names, action types and IDs are case sensitive.

```json
{"protocol":"VECP","version":"0.1","request":{"type":"project.create","fps":{"numerator":30000,"denominator":1001}}}
{"protocol":"VECP","version":"0.1","revision":0,"result":{}}
```

Every response carries the current `revision`, which is null before a project opens. Each response contains exactly one of `result` and `error`. Clients must check the response even when the process exits successfully. Request errors are reported per line.

```json
{"protocol":"VECP","version":"0.1","request":{"type":"actions.apply","expected_revision":0,"actions":[{"type":"timeline.split","clip":"missing","at":45,"right":"right"}]}}
{"protocol":"VECP","version":"0.1","revision":0,"error":{"code":"not_found","message":"Unknown video clip missing","action_index":0}}
```

Error codes include `invalid_request`, `unsupported_version`, `no_project`, `project_exists`, `invalid_timebase`, `invalid_action`, `not_found`, `revision_conflict`, `empty_history`, `invalid_recording`, `media_error`, `save_failed` and `render_failed`. Messages are human-readable and may change. `action_index` is zero-based when a batch action fails resolution or execution.

## Project time and timeline

- A project uses one immutable rational frame rate `numerator / denominator` between 1 and 240 FPS. The numerator is at most 1,000,000. Positions and intervals count frames from zero. Source and timeline ranges are half-open `[start, end)` and must have positive length. Default playback speed is 1×.
- The media registry maps caller-supplied IDs to absolute file paths, the primary stream length in project frames, video and audio stream indices, and the audio offset in samples relative to the primary video stream. The reference importer probes real stream metadata and floors the primary duration to a whole number of project frames. It accepts local MP4/MOV-family, WAV, FLAC, MP3, Ogg and AAC demuxers with a primary stream duration. Attached cover art does not count as video. Import is read-only.
- IDs contain 1–64 ASCII letters, digits, underscores or hyphens. Media IDs and clip IDs have separate namespaces. Clip IDs are unique across the two track types in the current state. The client can refer to IDs from observations within the same revision.
- Video clips form an ordered, gapless track. A clip starts at the previous clip's end minus its incoming dissolve length. Each adjacent dissolve overlaps both clips by that length. Every clip retains at least one frame outside adjacent dissolves, and the first clip has no incoming dissolve. The last clip end determines export duration.
- Audio placements use absolute sequence positions. They can overlap and are mixed with embedded clip audio. Video edits leave absolute audio placements at their specified positions. Output clips audio at the last video frame boundary and uses silence for gaps. Audio is stereo at 48 kHz. The adapter rounds absolute frame boundaries to the nearest sample, with ties rounded up.
- Video duration and audio placement ends are limited to 1,000,000,000 frames. This is a representation limit. Render capacity depends on input count, platform and media.

`timeline.inspect` returns `fps`, `timeline` (media registry, ordered video clips and audio placements), `video_spans` (computed timeline ranges by clip ID), and `duration_frames`. Video clip entries carry their source range, media ID, gain, saturation and incoming dissolve length. Audio clip entries carry their source range, media ID, placement and gain.

## Requests

| Request type | Fields besides `type` | Behavior |
|---|---|---|
| `capabilities` | None | Lists supported requests, actions, effects, transitions, limits and export format. Installation or codec failures surface when the backend runs. |
| `project.create` | `fps` | Opens one empty project at revision 0 in a fresh session. |
| `timeline.inspect` | None | Returns the current timeline observation. |
| `actions.apply` | `expected_revision`, `actions` | Applies 1–256 actions as one transaction. |
| `history.undo` | `expected_revision` | Moves to the previous edit state and records an undo event. |
| `history.redo` | `expected_revision` | Restores an undone state and records a redo event. |
| `history.events` | None | Returns a replayable `recording` with one event per successful state change. |
| `history.replay` | `recording` | Replays a recording in a fresh session. The entire replay must succeed before the project opens. |
| `export.video` | `expected_revision`, `path`, `width`, `height` | Exports the specified revision and returns the output path and frame count. Width and height must be even integers from 2 to 4096. |

## Action registry

An edit action uses `type` as its discriminator. `FrameRange` is an object with `start` and `end` fields.

| Action type | Fields besides `type` | Behavior |
|---|---|---|
| `media.import` | `id`, `source: {path}` | Probes local media and registers it under a fresh media ID. |
| `timeline.append` | `id`, `media`, `source: FrameRange` | Appends a video clip from a registered video asset. |
| `timeline.split` | `clip`, `at`, `right` | Splits strictly inside the video clip at the clip-relative offset `at`. The left clip keeps its ID and incoming dissolve. The right clip has a fresh ID and a hard cut. Both inherit gain and saturation. |
| `timeline.trim` | `clip`, `source: FrameRange` | Sets the source range within the original asset and recomputes downstream video placement. |
| `timeline.merge` | `left`, `right` | Joins consecutive clips with contiguous source ranges, identical media, gain and saturation, and a hard cut between them. Retains the left ID. |
| `transition.set` | `right`, `frames` | Sets the right clip's incoming dissolve. Zero restores a hard cut. A dissolve blends video and linearly fades the two clips' embedded audio. |
| `effect.apply` | `clip`, `effect: {id, amount}` | Sets clip saturation when `id` is `color.saturation`. The finite amount is in [0, 3], where 0 is grayscale and 1 is neutral. |
| `audio.add` | `id`, `media`, `source: FrameRange`, `at` | Places an audio-only asset on the audio track. `at` is an absolute sequence frame. |
| `audio.mix` | `clip`, `gain` | Sets finite linear gain in [0, 4] on a clip with audio. Default gain is 1. The export adapter applies an output peak limiter. |

## Transactions and recording

The client reads the latest revision before an edit, undo, redo or export. Successful edit batches, undo and redo increment the revision exactly once. An observation, export or failed operation leaves the revision unchanged. A version or revision mismatch is rejected before probing media or rendering.

The client can reference media and clips created earlier in the same batch. The adapter resolves imports into probed metadata, then the core applies edit actions in order to a private state and validates the timeline after each structural edit. Any failure discards the candidate and leaves undo, redo and recording unchanged. A new successful edit after undo clears the redo stack. Successful export writes no history event.

A recording object has `protocol`, `version`, `fps` and an ordered `events` array. Events contain `revision` (starting at 1) and `change`. Changes have `type: "batch"` plus `actions`, `type: "undo"`, or `type: "redo"`. In recorded import actions, `source` contains the resolved `path`, `source_frames`, `video_stream`, `audio_stream` and `audio_offset_samples`. A missing stream is represented by null on serialization. Replay uses recorded metadata and revalidates actions without opening media files. The same valid recording produces the same timeline, undo/redo state and revision. The client can save the recording outside the process for later replay.

## Local export

This transport is meant for a local caller authorized to read the named source files and write into the chosen output directory. It exposes no network listener. The renderer calls FFmpeg directly, restricts input protocols to local files and restricts supported demuxers. Output uses H.264 video and AAC audio in MP4 with aspect-preserving scaling and padding. The runtime probes the encoded frame count and stream durations before publishing the file. It stages output in the destination directory and publishes only to a new path. Existing projects, media and output files are never replaced.


## Native desktop adapter

The Qt editor can opt in to a same-user local socket with `--vecp`. The socket accepts one client at a time, uses the same JSON Lines envelope, and limits input lines to 64 KiB including the newline. It reports `backend: "catchim.desktop"` in capabilities, which lists the supported subset of the protocol.

Desktop `timeline.inspect` returns project and active-scene IDs, frame rate, canvas dimensions, ticks per second, and native tracks with lock state and clip IDs, type, media ID, start, duration and source in-point. `main_track` identifies the active scene’s main track. Timing fields ending in `_ticks` are in the native timebase. `video_sources` maps video media IDs to local source paths visible to the authorized socket client, or null when the source is unavailable. A desktop revision is an opaque integer for the current process. It changes when the editor publishes a timeline or project change. Use the latest observed value and reacquire it after reconnecting.

`selected_clips` lists the clip IDs selected when the observation was taken. Each clip's `plain_video` field indicates forward 1× video without keyframes. Clients may use these fields to resolve the selected target and determine whether the model supports the clip. Selection alone leaves the timeline revision unchanged. A Keep decision leaves both the timeline and its history unchanged and sends no edit action.

Desktop `actions.apply` accepts 1–256 actions per batch, subject to the socket message size. Each clip edit targets a different clip from the initial observation. Split right IDs must be fresh across the whole batch. Successful edit batches publish one revision and one Undo step. Failure rolls back earlier actions in the batch and preserves the revision and redo history. A single-action request returns its action result directly. A multi-action response returns `result.actions` in request order. An action failure reports its zero-based `action_index`.

For `timeline.split`, `at` is clip-relative at the project FPS. The adapter converts it to the nearest native tick and calls the native Split command, which keeps the requested right ID across Undo and Redo. The result returns both IDs. For `timeline.trim`, `source` is the retained half-open range of absolute media frames on the project timebase. The native adapter accepts a shrinking range. It keeps the source material at the same timeline positions, so trimming the left edge moves the clip's start right and leaves every other clip in place. The result returns the clip ID, timeline start, duration and source in-point in native ticks. The headless reference adapter packs its single sequential track after a trim.

Desktop `timeline.delete` takes `clip` and removes one forward 1× video clip without keyframes from an unlocked track. It returns the removed clip ID. Source media and the positions of other clips are retained. To remove the empty interval as part of the same edit, end the batch with `timeline.close_gaps`. Undo restores the original clip and source range. The native recorder writes `kiyoedit.drop/1` for manual Delete, including its original source in-point and duration. VECP batches do not generate manual labels.

Desktop batches may end with `{"type":"timeline.close_gaps"}`. It finds intervals between timeline zero and the last clip that contain no clip on any track, then moves every later clip by the elapsed empty time. Hidden and muted clips count as occupied intervals. Clips retain their source ranges and relative offsets across tracks during occupied spans. Bookmark endpoints follow the same time mapping, and points inside a closed interval meet at the join. If gap closure would move a locked clip, the batch rolls back. The result reports `removed_ticks` and the final `duration_ticks`. A standalone request on a continuous scene returns zero removed ticks at the current revision, preserving history.

Desktop `timeline.reorder` takes `clips`, a permutation of every clip ID in the scene's main track. It is a standalone action within `actions.apply`. The track must be unlocked and visible, contain 2–256 plain video clips in a continuous range starting at zero, with no occupied overlay tracks or bookmarks. By default, occupied audio tracks also prevent this action. Pass boolean `anchor_audio: true` to keep independent audio tracks at their existing timeline positions while the video moves. It moves whole clips while retaining their lengths, source ranges and IDs. The response contains the ordered IDs and duration in ticks. An identical order leaves revision and history intact. `timeline.inspect` reports eligibility as `orderable` and, with fixed audio, `orderable_with_anchored_audio`. With recording enabled, Ctrl+Shift+O explicitly approves the current order as a `kiyoedit.order/1` label. It publishes no edit revision.

Desktop `transition.inspect` takes `before` and `clip`, the outgoing and incoming video clip IDs. It returns `duration_ticks` for the current cut or Cross Dissolve and `max_duration_ticks` for the supported overlap. Both clips must be visible, forward 1×, on unlocked tracks with the incoming clip above the outgoing clip. The incoming clip starts during and ends at or after the end of the outgoing clip. No third visible visual clip may intersect the overlap. Other active transitions on the incoming clip are ineligible.

Desktop `transition.set` takes the same clips and integer `duration_ticks` from zero through the reported maximum. Zero selects a hard cut at the incoming clip start. Positive durations set the native Cross Dissolve on the incoming clip. The maximum is ten seconds or the overlap length, whichever is shorter. A batch contains only transition actions with distinct incoming clips. It validates every action before applying one undoable edit, and a batch with no changes leaves the revision intact. The response lists `transitions` with both IDs and the duration of each edit. `timeline.inspect` reports compatible video clip durations in `dissolve_ticks`. With recording enabled, Ctrl+Shift+T explicitly approves the selected pair as a `kiyoedit.transition/1` label. The label stores both source ranges, timeline placements, project FPS, the overlap limit, and the approved duration. Approving a transition does not edit the project.

Desktop `audio.set_gain` takes `clip` and absolute `gain_db` in the renderer range of −60 to +12 dB. It updates the clip's native volume and unit, and returns the clip ID and requested dB. The clip must have an audible, static foreground or background source without audio fades, processing, or retiming, and its track must be unlocked. The edit leaves timing, other clips and the source file intact. Undo restores the previous volume and unit. On eligible clips, `timeline.inspect` includes `static_audio` with the source path and current effective clip gain. With recording enabled, Ctrl+Shift+L approves a selected foreground and background pair in selection order as `kiyoedit.mix/1`. Both clips must overlap by at least one second. The label captures the source ranges, placement and gain of both clips.

Desktop `audio.set_gain_envelope` takes `clip` and 2–1024 `points`. Each point has integer clip-local `time_ticks` and an absolute `gain_db` from −60 to +12. Points increase strictly and cover clip zero through its exact duration. The runtime installs one native linear volume channel on eligible static audio. Existing volume automation must be removed before applying a replacement. The response includes the clip ID and point count. Undo restores the previous channel. Native projects save animation channels, tick positions, interpolation and curve handles in an optional field. Ctrl+Shift+L can approve the selected pair with an existing linear background volume channel as a `kiyoedit.duck/1` record. `timeline.inspect` exposes existing clip volume keyframes as `audio_gain_points` with clip-local ticks and dB values.

Desktop `color.grade` takes a video `clip` and `params` containing numeric `exposure` in [−4, 4] stops, `saturation` in [−1, 2], and `temperature` in [−1, 1]. It inserts or updates one native Color grading effect. Video must be visible and unlocked, run forward at 1×, and contain no masks, keyframes, or other active controls. The original media and clip timing are retained. `timeline.inspect` exposes `color_grade` with the current settings or an empty object for an eligible ungraded source. Ctrl+Shift+G records an explicit approval as `kiyoedit.grade/1`. Its first selected clip is the clean reference, and the second carries the approved effect.

The desktop adapter accepts video at forward 1× speed without keyframes for Split and Trim and applies the editor's placement and edit constraints. It reports `editor_busy` while a mouse gesture or modal dialog is active. The Qt app owns project state and command history, including normal Undo and Redo.

Desktop `project.save` takes `expected_revision` and a new `.catchim` or `.json` path in an existing directory. It saves the complete project with the active scene and absolute local media references. The file opens in Catchim's normal Open Project flow. The destination filesystem must support hard links so publication preserves existing files. The result contains `path`, `project`, `scene`, and `source_revision`. The open project and its history retain their state. The project copy references the original media files.

Desktop `export.video` uses the same envelope and fields as the headless request. It is advertised when native decoding, FFmpeg and ffprobe are available. It snapshots the active scene and its media references at the requested revision, renders through the Qt export worker, mixes stereo audio at 48 kHz, and publishes a verified H.264/AAC MP4 at a new path. It returns `path`, `duration_frames` and `source_revision`. The protocol processes later requests on the connection after the export reply. Edits in the Qt UI can continue during export. Disconnecting cancels the worker and prevents publication before completion. Destination filesystems must support hard links.
