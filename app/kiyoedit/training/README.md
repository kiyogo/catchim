# Train KiyoEdit from native edits

The `auto` policy chooses Keep, Split, Trim start or Trim end for one video clip. It learns the action type and, for an edit, the frame boundary. The self-trained network uses a convolutional encoder for video and an audio encoder for frequency bands. Training selects weights on validation footage and measures the selected checkpoint on a separate test set. Split and both Trim tasks also have dedicated checkpoint modes.

The policy supports one forward 1× video clip without keyframes. Each window covers up to 30 seconds and 1,200 frames. Training crops longer edits around the labeled point and samples a window for Keep. Auto validation and inference scan overlapping windows across the whole clip. Decode and model latency grow with clip length.

## Record the first dataset

1. Choose footage you own or have permission to use for training. Keep the original files where the app can read them.
2. Run the Qt desktop editor with an unused file path. For example, `Catchim --vecp-record "$PWD/train.jsonl"`.
3. Import each source and place it on the timeline. Use **S** or the native Split action for a split. Drag one edge inward for a trim. For a Keep label, select exactly one clip and press **Ctrl+Shift+K**. The terminal confirms Keep recording. Close the app when you finish the session.
4. Create separate projects and use independent source footage for `train.jsonl`, `validation.jsonl`, and `test.jsonl`. Include examples of all four decisions in each partition. Start with short clips and one editorial brief, such as removing setup and wind-down while keeping the main action. Reserve the test footage for final evaluation.

The JSONL holds local file paths and edit metadata. Media stays on disk. The recorder includes Undo and Redo of manual edits. Automated VECP edits are excluded. Keep labels are independent of the editor's Undo history. Auto training uses the latest active label for the same source window in a project scene. Supply logs in recording order when using multiple sessions. Clip deletion leaves earlier labels in the log. Each demonstration needs at least two frames, and trim or split must choose an interior boundary at the project frame rate.

## Install, train and evaluate on Linux

From `app/kiyoedit/training`, use FFmpeg and ffprobe on PATH and a Python 3.12 CPU environment.

```sh
uv venv --python 3.12 ~/.venvs/kiyoedit
uv pip install --python ~/.venvs/kiyoedit/bin/python 'torch==2.7.1+cpu' --index-url https://download.pytorch.org/whl/cpu

~/.venvs/kiyoedit/bin/python -m unittest -v
~/.venvs/kiyoedit/bin/python cut_policy.py inspect-dataset \
  --train /path/to/train.jsonl --validation /path/to/validation.jsonl --test /path/to/test.jsonl
~/.venvs/kiyoedit/bin/python cut_policy.py train --task auto \
  --train /path/to/train.jsonl --validation /path/to/validation.jsonl --output /new/path/action-policy.pt
~/.venvs/kiyoedit/bin/python cut_policy.py evaluate \
  --checkpoint /new/path/action-policy.pt --test /path/to/test.jsonl
```

Use `--task assemble` on the `inspect-dataset` and `train` commands to add a **Drop** decision to Keep, Split, Trim start and Trim end. In a recording session, select a video clip and press **Delete** to capture its prior source range as a Drop example. An Undo deactivates that label and Redo restores it. Use all five decisions in each partition. Existing Auto checkpoints and training commands keep the four-decision vocabulary.

For Assemble with `--vision dinov2`, the policy uses the appearance descriptors of the sampled frames as well as the changes around frame boundaries. The `apply` command requires a desktop build that advertises `timeline.delete`. Use `--close-gaps` to remove empty intervals created by Drop in the same native Undo step. Scene mode stops if the policy proposes dropping every eligible clip. Select explicit clip IDs when you intend to remove those clips.

Pass `--task trim-start` or `--task trim-end` to train from the corresponding manual edge gestures. Split remains the default for existing recordings and checkpoints. The evaluator automatically uses the task stored with the checkpoint.

Repeat a dataset flag to load multiple sessions. Dataset inspection counts the active labels and checks all three partitions for shared project IDs or identical source bytes. Use different original footage even when the files are re-encoded. Auto evaluation reports the four-action confusion matrix, the rate of correct decisions within two frames, frame error on correctly identified edits, and the false edit rate on Keep examples. The dedicated Split and Trim tasks report cut error with midpoint and adjacent RGB-difference baselines.

Launch `Catchim --vecp`, select clips on the timeline, and use the socket announced by the app.

```sh
~/.venvs/kiyoedit/bin/python cut_policy.py apply \
  --checkpoint /new/path/action-policy.pt --socket /tmp/catchim-vecp-...
```

Repeat `--clip CLIP_ID` to choose clips by ID, or pass `--scene` to analyze the supported video clips in the active scene. Scene summaries include reasons for skipped video clips, including locked tracks, unavailable sources or unsupported clip settings. Add `--export /new/path/edit.mp4` to export the native scene at the batch revision, including a scene where all decisions were Keep. The client uses the current canvas dimensions by default. Use `--export-size 1280 720` to set the output dimensions explicitly.

The client loads the checkpoint once and resolves each clip and source from the initial observation. It plans the entire group, then submits all Split and Trim actions in one VECP transaction at the observed revision. Keep retains the full source range of that clip. An intervening timeline edit yields a revision conflict. One native Undo restores the entire batch. Trim preserves the placement of other clips. If the untouched edge is off the frame grid, it rounds inward to keep the emitted range inside the clip.

Add `--close-gaps` to compact the active scene after those decisions in the same Undo step. This scene-wide operation removes intervals with no clips on any track. Existing empty intervals are included. Sound beds and overlays keep the intervals they cover, and the operation rolls back if a locked clip would move. The response includes the removed time in ticks.

Add `--save-project /new/path/edit.catchim` to save an editable copy. Use Catchim's Open Project command or launch `Catchim --open-project /new/path/edit.catchim` to reopen it. You can combine saving with `--export`. Both requests use the revision produced by the edit. The project is published first and can be reopened if a later video export fails. It references the existing media files at their original locations.

## Learn scene order

Arrange 2–8 clips on the native main track, then press **Ctrl+Shift+O** while recording. The scene must be continuous from zero, on an unlocked visible video track, with empty secondary tracks and no bookmarks. Use the shortcut again after correcting the sequence. Training uses the latest approved order for a project scene. Use separate source footage and project IDs for each partition.

The sequence policy learns which shot ends and beginnings belong together using frozen DINOv2 appearance, thumbnails and audio spectra. It chooses the highest-scoring order over all shots. It uses neither input filenames nor original source offsets as features. The evaluator shuffles each held-out scene and compares the trained policy with the shuffled input and RGB-only matching. Contiguous source clips measure continuity. Professional editorial ordering needs independent authored timelines and a separate evaluation.

```sh
python sequence_policy.py train --device vulkan --train /path/to/train.jsonl \
  --validation /path/to/validation.jsonl --output /new/path/order.pt
python sequence_policy.py evaluate --checkpoint /new/path/order.pt --test /path/to/test.jsonl
python sequence_policy.py apply --checkpoint /new/path/order.pt --socket /tmp/catchim-vecp-... \
  --save-project /new/path/ordered.catchim --export /new/path/ordered.mp4
```

This task uses the same Python environment, with Transformers and DINOv2 weights installed. Vulkan training also requires wgpu. Native Undo restores the full pre-inference scene order.

## Learn background gain

Set the foreground and background levels in the native editor and approve the balance with **Ctrl+Shift+L** while recording. Select the foreground first and Ctrl-select the background second. Use forward 1× video or audio clips with at least one second of overlap and with static audible gain, without fades or audio processing. The most recent approval for the same pair replaces earlier labels. Approve mixes from different speakers, music sources and projects in the training, validation and test sets.

The policy learns the background dB level from the audio where the clips overlap. It uses measured energy, peaks and speech-band energy and leaves the foreground unchanged. Start the editor with `--vecp` and use clip IDs from `timeline.inspect`.

```sh
python mix_policy.py train --train /path/to/train.jsonl \
  --validation /path/to/validation.jsonl --output /new/path/mix.pt
python mix_policy.py evaluate --checkpoint /new/path/mix.pt --test /path/to/test.jsonl
python mix_policy.py apply --checkpoint /new/path/mix.pt --socket /tmp/catchim-vecp-... \
  --reference foreground-id --bed music-id --save-project /new/path/mix.catchim --export /new/path/mix.mp4
```

Training fits a regularized regression on the CPU. Evaluation reports gain error on held-out approved mixes and compares it with a fixed foreground/background ratio calibrated on training data. The applied gain is a clip property that can be adjusted in the native inspector or reverted with Undo.

## Learn when to duck background audio

Approve selected foreground and background clips with **Ctrl+Shift+L** after adding linear volume keyframes to the background. The recorder stores their clip-local positions and dB levels. Use distinct source material per partition. Train on examples containing both restored and lowered gain. The classifier learns when to lower the bed from foreground audio. The separate static mix checkpoint supplies the lowered gain, and the applied native volume channel ramps into and out of detected speech. Up to two minutes of overlap are analyzed per pair.

```sh
python duck_policy.py train --device vulkan --train /path/to/train.jsonl \
  --validation /path/to/validation.jsonl --output /new/path/duck.pt
python duck_policy.py evaluate --checkpoint /new/path/duck.pt --test /path/to/test.jsonl
python duck_policy.py apply --checkpoint /new/path/duck.pt --mix-checkpoint /path/to/mix.pt \
  --socket /tmp/catchim-vecp-... --reference voice-id --bed music-id \
  --save-project /new/path/ducked.catchim --export /new/path/ducked.mp4
```

Evaluation reports precision, recall and F1 per 50 ms frame against the approved envelope, beside an energy threshold calibrated on validation. The app keeps the resulting keyframes editable and one Undo restores the original static gain. Existing volume automation is protected from automatic replacement.

## Learn reference-guided color correction

In the native editor, select a reference clip with the desired look already baked into its media. Ctrl-select the target after approving its Color grading effect in the inspector. Press **Ctrl+Shift+G** while recording to keep the pair and the approved exposure, saturation, and temperature. The recorder uses visible forward 1× video with neither masks nor keyframes. The target's only effect is Color grading, with the remaining controls neutral. The native command can insert a grade or update the existing compatible effect.

```sh
python grade_policy.py train --train /path/to/train.jsonl \
  --validation /path/to/validation.jsonl --output /new/path/grade.pt
python grade_policy.py evaluate --checkpoint /new/path/grade.pt --test /path/to/test.jsonl
python grade_policy.py apply --checkpoint /new/path/grade.pt --socket /tmp/catchim-vecp-... \
  --reference reference-id --target target-id --save-project /new/path/graded.catchim --export /new/path/graded.mp4
```

The model fits the approved controls from sampled color measurements and keeps its corrections editable in the native effect. Use separate original footage across partitions. For aligned before-and-after pairs, add `--paired-pixels` to compare sampled color error. The pixel comparison requires the same content and timing in each pair.

## Learn cross dissolves from native transitions

Start Catchim with `--vecp-record /new/path/transitions.jsonl`. Prepare a pair of overlapping video clips with the incoming clip above the outgoing clip and no other visual clip in the overlap. Use the native Cross Dissolve control or leave the hard cut, then select both clips and press Ctrl+Shift+T to approve the current edit. VECP model actions do not create an approval.

```sh
~/.venvs/kiyoedit/bin/python transition_policy.py train --device vulkan \
  --train /path/to/train.jsonl --validation /path/to/validation.jsonl --output /new/path/transition.pt
~/.venvs/kiyoedit/bin/python transition_policy.py evaluate \
  --checkpoint /path/to/transition.pt --test /path/to/test.jsonl
```

The model learns cut versus dissolve from aligned video and audio during the overlap, including descriptors from frozen DINOv2. A regularized regressor estimates dissolve duration from positive examples. Use distinct source footage and projects across splits. Evaluation reports balanced accuracy, false dissolves, and timing error alongside always-cut and fixed-dissolve baselines.

Pass `--max-validation-false-dissolves COUNT` to calibrate a conservative threshold from labeled hard cuts in the validation partition. The threshold is stored with the selected weights and used for test evaluation and native edits. The count is a validation target. Use separately held-out footage to measure false dissolves on new projects.

## Edit a saved Catchim project

Run any combination of the trained policies in a private native Catchim session on Linux with FFmpeg, FFprobe, and the training environment installed.

```sh
~/.venvs/kiyoedit/bin/python edit_project.py --catchim /path/to/bin/Catchim \
  --project /path/to/source.catchim --brief /path/to/brief.json --output-parent /path/to/results
```

```json
{
  "schema": "kiyoedit.edit/1",
  "cut": {"checkpoint": "assembly.pt", "clips": ["candidate-clip"]},
  "order": {"checkpoint": "sequence.pt", "anchor_audio": true},
  "grade": {
    "checkpoint": "grade.pt",
    "reference": {"path": "color-reference.mkv", "duration_ticks": 360000}
  },
  "audio": {
    "checkpoint": "mix.pt",
    "duck_checkpoint": "duck.pt",
    "foreground": "voice-clip",
    "background": "music-clip"
  }
}
```

Paths in the brief are relative to the brief file. Use clip IDs from VECP `timeline.inspect`. The policies run in cut, order, grade, transition, then audio order, reading the active scene after each stage. Omit stages you do not need.

- Cut uses eligible video in the scene when `clips` is omitted. Set `close_gaps` to request native gap closure. Where audio spans a visual gap, the video track can remain discontinuous and the order stage will reject it.
- Order requires continuous forward video on the main track without overlays or bookmarks, within the sequence policy's shot limit. Enable `anchor_audio` when independent audio should keep its timing, such as narration or background music.
- Grade samples the external reference at `source_in_ticks` (default 0) for `duration_ticks` (default one second, 120000 ticks). Set `targets` to a list of clip IDs, or omit it to grade the main track after earlier edits.
- Transition takes a checkpoint and `pairs` such as `[["outgoing-id", "incoming-id"]]`. Prepare each overlap in Catchim. Use the order stage when the current project meets its separate continuous-main-track requirement.
- Audio applies a learned static background gain when only `checkpoint` is supplied. Add `duck_checkpoint` to use that learned gain where the ducking model detects speech and preserve the existing gain elsewhere.

Catchim saves an editable project and exports an MP4, using the project canvas unless you pass `--size WIDTH HEIGHT`. The command checks the reopened timeline and MP4 streams before it outputs a fresh directory with `edited.catchim`, `edited.mp4` and `report.json`. The report includes the model decisions and timeline observations. Failed stages discard the private edits and leave the input project untouched. The output project refers to the original media files.

## Compare rendered drafts

Use `draft_review.py prepare` to render the original and a policy-generated alternative. Pass `--alternative` instead of `--brief` to compare two saved drafts of the same project and active scene. Catchim exports both proxies, reopens each saved project and presents them under randomly assigned A and B labels.

```sh
python draft_review.py prepare --catchim /path/to/bin/Catchim --project /path/to/source.catchim \
  --brief /path/to/brief.json --criterion "Smooth visual continuity" --rights /path/to/rights.json \
  --size 320 180 --output-parent /path/to/reviews
python draft_review.py label --review /path/to/review.json --choice A \
  --reviewer editor-1 --output /path/to/train/label.json
```

For a transition comparison, create overlapping clips in Catchim and pass their IDs to `prepare-transition`. Both drafts use the same project and media. VECP applies a hard cut to one draft and the requested Cross Dissolve duration to the other. The duration uses native timeline ticks, with 120,000 ticks per second. The same label and finalize commands work for these reviews.

```sh
python draft_review.py prepare-transition --catchim /path/to/bin/Catchim \
  --project /path/to/source.catchim --before outgoing-id --after incoming-id \
  --dissolve-ticks 66000 --criterion "Continuity across the scene change" \
  --rights /path/to/rights.json --output-parent /path/to/reviews
```

Open `A/edited.mp4` and `B/edited.mp4` before labeling. Choose `tie` if both satisfy the criterion equally. The rights file has schema `kiyoedit.draft-rights/1` and a `sources` array. Each entry gives a media `path`, stable original-source `origin` and `license`. Relative paths resolve against the rights file. Training checks project IDs, original-source identifiers and media hashes across splits. Review labels and file hashes stay with the named drafts.

```sh
python draft_critic.py train --device vulkan --train /path/to/train \
  --validation /path/to/validation --output /new/path/critic.pt
python draft_critic.py evaluate --checkpoint /path/to/critic.pt --test /path/to/test
python draft_critic.py select --checkpoint /path/to/critic.pt --review /path/to/new/review.json \
  --catchim /path/to/bin/Catchim --output-parent /path/to/results
```

The critic learns preferences for one criterion from bounded windows of rendered video and audio. A manual selection uses `draft_review.py finalize --choice A`. Both commands re-export the chosen timeline at the project canvas size or an explicit `--size`, preserve the editable project and verify the reopened timeline. Evaluation reports reviewer overlap separately from project and source separation.

Pass the same `--feature-cache /path/to/cache` to repeated critic training or evaluation runs to reuse rendered audio and video descriptors. Both commands still verify the review receipts and source partition checks. The cache keys include the rendered videos, reports, feature extraction code and runtime versions. Cache entries contain feature rows only.

Use `draft_critic.py train --zero-init` to start both linear preference scores at zero when comparing runs across seeds or hardware. The training labels still drive the weight updates. The chosen checkpoint records the initialization mode.

To train on the same audiovisual inputs on different machines, export a feature table from the intended inference environment. Copy the table along with the checked review artifacts and pass `--feature-table` to training. The trainer still validates the dataset split and requires the exact video and render report hashes for each row.

```sh
python draft_critic.py export-features --labels /path/to/train --labels /path/to/validation \
  --output /new/path/draft-features.pt
python draft_critic.py train --device vulkan --zero-init --train /path/to/train \
  --validation /path/to/validation --feature-table /path/to/draft-features.pt --output /new/path/critic.pt
```

## Add pretrained visual context

Install Transformers and train with `--vision dinov2` to add a frozen 22M-parameter visual encoder to the self-trained policy.

```sh
uv pip install --python ~/.venvs/kiyoedit/bin/python 'transformers==4.51.3' 'numpy<3' pillow
~/.venvs/kiyoedit/bin/python cut_policy.py train --task auto --vision dinov2 \
  --train /path/to/train.jsonl --validation /path/to/validation.jsonl --output /new/path/dino-action-policy.pt
```

The model loads the pinned Apache-2.0 checkpoint from Hugging Face on first use and caches it locally. Use `HF_HUB_OFFLINE=1` once the weights are cached. The encoder reads 112×112 frames at about four samples per second, supplies context around each candidate boundary, and stays frozen. RGB and audio at the project frame rate supply finer information. Evaluation and apply use the visual encoder recorded by the checkpoint. [DINOv2-small model card](https://huggingface.co/facebook/dinov2-small/tree/ed25f3a31f01632728cabb09d1542f84ab7b0056)

## Train on a Vulkan GPU

Install `wgpu==0.28.1` and NumPy into the same Python environment. The Vulkan trainer requires a discrete or integrated Vulkan adapter. It records the selected adapter in the checkpoint and training report. The GPU computes logits, cross-entropy gradients and weight updates for the action and boundary classifiers. FFmpeg, fixed feature extraction, frozen DINOv2 descriptors and validation use the CPU in this path. The checkpoint runs through the same Qt application command as other policies.

```sh
uv pip install --python ~/.venvs/kiyoedit/bin/python 'wgpu==0.28.1' 'numpy<3'
KIYOEDIT_TEST_VULKAN=1 ~/.venvs/kiyoedit/bin/python -m unittest -v test_vulkan_training
~/.venvs/kiyoedit/bin/python cut_policy.py train --task auto --device vulkan --vision dinov2 \
  --train /path/to/train.jsonl --validation /path/to/validation.jsonl --output /new/path/gpu-action-policy.pt
```

Add `--balance-actions` to give each recorded action equal total weight in the Vulkan action loss. Weights come from the training partition. Every example still contributes to training, and the boundary loss uses its original weights. Compare validation confusion matrices, including Drop recall and false edits on Keep, before choosing a checkpoint for final evaluation.

## Build a benchmark from Commons footage

`commons_corpus.py` accepts a source manifest with a `kiyoedit.commons-sources/1` schema and a `sources` array. Each entry has `id`, `title`, `author`, `page`, `download`, `license`, `license_url`, `sha1`, `bytes`, `seconds` and `partition`. Use Commons file pages with CC BY 4.0 or CC0 and the checksums published by Commons. Assign a creator to one partition and provide at least two sources per partition in pairs. With `--download`, the tool fetches missing footage directly from Wikimedia and checks its published size and digest. Existing raw files use the manifest ID as their filename.

```sh
~/.venvs/kiyoedit/bin/python commons_corpus.py --download \
  --manifest /path/to/sources.json --raw /path/to/raw --output /new/path/commons-edits
```

Each pair supplies a continuous Keep clip, a Split clip assembled from two shots, and Trim examples with added held frames and silence at an edge. The labels describe these generated edit tasks. The catalog and per-example lineage accompany the local dataset. Preserve source credit and license details when distributing a derived video.

## Evaluate cuts in released films

The open-film reference set contains 68 reviewed three-second windows from Big Buck Bunny, Sintel, and Tears of Steel. It pairs 34 hard cuts with 34 continuous shots. Each film is credited in the manifest. The manifest pins the reviewed 24 fps MP4 copies by SHA-256 and records markers in absolute frame numbers. Supply the matching normalized files in the media directory. [Open-film manifest](benchmarks/open-films.json)

Candidate cuts were sampled across each film using FFmpeg's scene score, then reviewed beside the frames immediately before and after the marker. Continuous-shot windows were reviewed at seven positions. The selection excludes ambiguous transitions, titles, and credits. Candidate sampling favors visible shot changes. These windows measure recognition and localization of existing cuts in released footage. Editorial decisions on raw footage and sequence pacing require paired source material and edit references.

```sh
~/.venvs/kiyoedit/bin/python reviewed_cut_benchmark.py \
  --checkpoint /path/to/action-policy.pt --manifest benchmarks/open-films.json \
  --media-dir /path/to/reviewed-film-files
```

The report separates the full Assembly or Auto decision from localization with Split forced, and gives midpoint and adjacent-RGB baselines. It reports effects on continuous shots and results per film. Keep the manifest out of training and validation when using it as a final evaluation set.

## Reproduce the tests

Run `python smoke.py --task auto --out /existing/empty/directory --vecp /path/to/target/release/kiyoedit` with the same environment. Add `--vision dinov2` to exercise the frozen visual backbone. The smoke test encodes 64 training clips, 16 validation clips, and 16 held-out clips, trains the action policy, applies all four decisions and exports video with audio. It also tests a 34-second Keep decision across two decoding windows. Use independent footage with human edits to measure editorial quality.

After building the native Qt regression target, the same checkpoint can drive a real offscreen Qt timeline. Pass the Python interpreter, policy script and the smoke report to the regression executable.

```sh
/path/to/catchim_vecp_regression -platform offscreen \
  ~/.venvs/kiyoedit/bin/python "$PWD/cut_policy.py" /path/to/evaluation.json /existing/empty/native-exports
```

The final argument is optional. With an Auto report, the Qt regression exports one MP4 per decision, `scene.mp4` for the combined edit, and `scene-compacted.mp4` after gap closure. It saves that compacted project as `scene-compacted.catchim`, opens the project in another editor window, and exports it again. With a single-task report, pass a new MP4 path instead.
