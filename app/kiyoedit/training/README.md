# Train a split-point policy

KiyoEdit's first learned policy ranks the frame boundaries inside one video clip. A spatial convolutional encoder learns visual features from frames. A separate audio encoder processes frequency bands from the same time intervals. The scorer learns from recorded Split commands with supervised cross-entropy. Training initializes its weights locally, selects a checkpoint on validation clips, and evaluates on a third dataset. Inference emits a typed VECP `timeline.split` action.

The model currently has one action, one forward 1× video clip, and no abstain decision. It scores up to 30 seconds and 1,200 frames per window. Training crops longer clips to a window containing the labeled point. Inference and held-out evaluation scan overlapping windows and keep the best score for the entire clip. The prototype measures cut placement under a one-cut task. Decode and model latency still grow with clip length.

## Record the first dataset

1. Choose footage you own or have permission to use for training. Keep the original files where the app can read them.
2. Run the Qt desktop editor with an unused file path. For example, `Catchim --vecp-record "$PWD/train.jsonl"`.
3. Import a clip, place it on the timeline, and split it once at the point you would keep. Use **S**, the timeline Split button or the clip's Split menu. Practice cuts you undo stay out of the dataset unless you redo them. The recorder captures Split/Undo/Redo for supported video clips and excludes automated cuts. Stop the app when you finish the session.
4. Use separate projects and source footage for `train.jsonl`, `validation.jsonl`, and `test.jsonl`. Start with short clips and one editorial intent, such as cutting on the moment the subject completes an action. Keep the test footage for final evaluation.

The JSONL contains file paths and edit metadata. Media bytes stay on disk. No telemetry or cloud uploads are involved. The prototype learns active split commands and ignores later editorial operations such as trim or clip deletion. Keep the training sessions focused on the cut you want to demonstrate. Each active split should occupy an interior frame at the recorded project frame rate.

## Install, train and evaluate on Linux

From `app/kiyoedit/training`, use FFmpeg and ffprobe on PATH and a Python 3.12 CPU environment.

```sh
uv venv --python 3.12 ~/.venvs/kiyoedit
uv pip install --python ~/.venvs/kiyoedit/bin/python 'torch==2.7.1+cpu' --index-url https://download.pytorch.org/whl/cpu

~/.venvs/kiyoedit/bin/python -m unittest -v
~/.venvs/kiyoedit/bin/python cut_policy.py train \
  --train /path/to/train.jsonl --validation /path/to/validation.jsonl --output /new/path/cut-policy.pt
~/.venvs/kiyoedit/bin/python cut_policy.py evaluate \
  --checkpoint /path/to/cut-policy.pt --test /path/to/test.jsonl
```

Repeat a dataset flag to load multiple sessions. The trainer rejects projects or identical source bytes shared across datasets. Separating copies of the same footage that were re-encoded is the dataset owner's responsibility. Validation frame error describes the selected window and recorded cut. Held-out evaluation ranks the entire clip. The evaluator reports mean absolute error, fraction of predictions within two frames, and baselines for the midpoint and for adjacent RGB frame differences.

Launch `Catchim --vecp`, get the clip's ID from VECP `timeline.inspect`, and use the socket announced by the app.

```sh
~/.venvs/kiyoedit/bin/python cut_policy.py apply \
  --checkpoint /path/to/cut-policy.pt --socket /tmp/catchim-vecp-... --clip CLIP_ID
```

The client resolves the source from the selected clip's native observation. It submits exactly one split and uses the observed revision, so an intervening UI edit yields a revision conflict. Use the normal Undo shortcut to undo an applied split.

## Add pretrained visual context

Install Transformers and train with `--vision dinov2` to add a frozen 22M-parameter visual encoder to the self-trained policy.

```sh
uv pip install --python ~/.venvs/kiyoedit/bin/python 'transformers==4.51.3' 'numpy<3' pillow
~/.venvs/kiyoedit/bin/python cut_policy.py train --vision dinov2 \
  --train /path/to/train.jsonl --validation /path/to/validation.jsonl --output /new/path/dino-cut-policy.pt
```

The model loads the pinned Apache-2.0 checkpoint from Hugging Face on first use and caches it locally. Use `HF_HUB_OFFLINE=1` once the weights are cached. The encoder reads 112×112 frames at about four samples per second, supplies context around each candidate boundary, and stays frozen. RGB and audio at the project frame rate supply finer information. Evaluation and apply use the visual encoder recorded by the checkpoint. [DINOv2-small model card](https://huggingface.co/facebook/dinov2-small/tree/ed25f3a31f01632728cabb09d1542f84ab7b0056)

## Reproduce the tests

Run `python smoke.py --out /existing/empty/directory --vecp /path/to/target/release/kiyoedit` with the same environment. Add `--vision dinov2` to test the pretrained path. The smoke test generates and encodes 18 training clips, 6 validation clips, and 6 held-out clips with deterministic, varied boundaries, trains real weights, scores the held-out set, exports an MP4 from a predicted VECP split, and tests a 34-second clip with a cut beyond the first decoding window. These generated clips test the software path. Use human edits on independent footage to measure editorial quality.

After building the native Qt regression target, the same checkpoint can drive a real offscreen Qt timeline. Pass the Python interpreter, policy script and the smoke report to the regression executable.

```sh
/path/to/catchim_vecp_regression -platform offscreen \
  ~/.venvs/kiyoedit/bin/python "$PWD/cut_policy.py" /path/to/evaluation.json
```
