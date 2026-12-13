"""Learn a pairwise critic from approved native Catchim renders."""

import argparse
from contextlib import ExitStack
from dataclasses import dataclass
from fractions import Fraction
from inspect import getsource
import math
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile

import torch
from torch import nn
from torch.nn import functional as F

import vision
from cut_policy import command, input_args, require_disjoint, save_checkpoint
from draft_review import CHOICES, PREFERENCE, digest, finalize_review, load_review, read_json

CHECKPOINT = "kiyoedit.draft-critic/1"
FEATURE_TABLE = "kiyoedit.draft-feature-table/1"
REVIEW_FPS = 16
MAX_WINDOWS = 8
FEATURE_ROW = struct.Struct("<30f")
CHECKSUM_BYTES = hashlib.sha256().digest_size


@dataclass
class Preference:
    path: Path
    review: dict
    reviewer: str
    choice: str


def read_preferences(inputs):
    paths = [path for location in inputs for path in
             (sorted(location.glob("*.json")) if location.is_dir() else [location])]
    entries, reviews = [], {}
    keys = set()
    for path in paths:
        item = read_json(path)
        if (item["schema"] != PREFERENCE or item["choice"] not in (*CHOICES, "tie")
                or not isinstance(item["reviewer"], str) or not item["reviewer"].strip()):
            raise ValueError(f"Invalid preference label: {path}")
        review_path = (path.parent / item["review"]).resolve(strict=True)
        if digest(review_path) != item["review_sha256"]:
            raise ValueError(f"The recorded review has changed: {path}")
        if review_path not in reviews:
            reviews[review_path] = load_review(review_path)
        review = reviews[review_path]
        rights = review["rights"]
        if not rights or {source["path"] for source in rights} != set(review["assets"]):
            raise ValueError(f"Training media needs complete rights metadata: {path}")
        same_video = review["drafts"]["A"]["edited.mp4"] == review["drafts"]["B"]["edited.mp4"]
        if same_video and item["choice"] != "tie":
            raise ValueError(f"Decisive label for identical drafts: {path}")
        key = item["review_sha256"], item["reviewer"]
        if key in keys:
            raise ValueError(f"Duplicate reviewer vote: {path}")
        keys.add(key)
        entries.append(Preference(review_path, review, item["reviewer"], item["choice"]))
    if not entries:
        raise ValueError("No draft preferences found")
    criteria = {entry.review["criterion"] for entry in entries}
    if len(criteria) != 1:
        raise ValueError("Use one evaluation criterion per critic")
    return entries, criteria.pop()


def identity(entries):
    def stable(value):
        return hashlib.sha256(value.encode()).hexdigest()

    projects = {stable(item.review["project"]) for item in entries}
    sources = {stable("origin:" + entry["origin"]) for item in entries for entry in item.review["rights"]}
    sources.update(value for item in entries for value in item.review["assets"].values())
    return {"projects": sorted(projects), "sources": sorted(sources)}


def video_info(report):
    streams = report["mp4"]["streams"]
    video, = (item for item in streams if item["codec_type"] == "video")
    duration = float(int(video["nb_read_packets"]) / Fraction(video["avg_frame_rate"]))
    if duration < 2 / REVIEW_FPS:
        raise ValueError("The draft is too short for rendered comparison")
    return duration, any(item["codec_type"] == "audio" for item in streams)


def sample_centers(reports):
    duration = max(video_info(report)[0] for report in reports)
    markers = {duration / 2}
    for report in reports:
        ticks = report["after"]["ticks_per_second"]
        clips = [clip for track in report["after"]["tracks"] for clip in track["clips"]]
        for clip in clips:
            if clip["type"] in ("video", "audio"):
                start = clip["start_ticks"]
                markers.update((start / ticks, (start + clip["duration_ticks"]) / ticks))
    interior = sorted(point for point in markers if .25 < point < duration - .25)
    # Compare the same timeline times, even when an edit changes the length of one draft.
    if len(interior) > MAX_WINDOWS - 2:
        interior = [interior[round(i * (len(interior) - 1) / (MAX_WINDOWS - 3))] for i in range(MAX_WINDOWS - 2)]
    return [.25, *interior, max(.25, duration - .25)]


def read_window(path, start, span, audio):
    decode = ["ffmpeg", "-v", "error", "-xerror", "-nostdin", "-ss", f"{start:.8f}",
              *input_args(path, "mov"), "-t", f"{span:.8f}"]
    raw = command([*decode, "-map", "0:v:0", "-an", "-filter_threads", "1",
                   "-vf", f"fps={REVIEW_FPS}:start_time=0,scale={vision.SIZE}:{vision.SIZE}:flags=area",
                   "-threads:v", "1", "-c:v", "rawvideo", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"])
    raw_audio = command([*decode, "-map", "0:a:0", "-vn", "-ac", "1", "-ar", "8000", "-f", "f32le", "pipe:1"]) if audio else b""
    if len(raw) < 2 * vision.SIZE * vision.SIZE * 3:
        raise ValueError(f"Too few decoded frames to compare {path}")
    frames = torch.frombuffer(bytearray(raw), dtype=torch.uint8)
    frames = frames.reshape(-1, vision.SIZE, vision.SIZE, 3).permute(0, 3, 1, 2)
    wave = torch.frombuffer(bytearray(raw_audio), dtype=torch.float32) if raw_audio else torch.zeros(1)
    return frames, wave


def window_features(frames, wave):
    rgb = frames.float() / 255
    change = (rgb[1:] - rgb[:-1]).abs().mean((1, 2, 3))
    semantic = vision.context_deltas(frames, stride=4).mean(1)
    brightness = rgb.mean((1, 2, 3))
    audio = wave.abs()
    return torch.stack((
        change.mean(), change.max(), change.std(unbiased=False),
        change.max() / (change.mean() + .005), (change < .004).float().mean(),
        semantic.mean(), semantic.max(), brightness.mean(),
        (brightness < .025).float().mean(), (rgb > .98).float().mean(),
        audio.square().mean().clamp_min(1e-9).log10(), audio.max(),
        (audio < .003).float().mean(), (audio >= .99).float().mean(),
    ))


def describe(path, report, centers):
    duration, audio = video_info(report)
    span = min(.875, duration)
    starts = sorted({max(0., min(duration - span, point - span / 2)) for point in centers})
    windows = torch.stack([window_features(*read_window(path, start, span, audio)) for start in starts])
    return torch.cat((windows.mean(0), windows.amax(0), torch.tensor([duration, float(audio)])))


def difference(review_path):
    reports = [read_json(review_path.parent / choice / "report.json") for choice in CHOICES]
    centers = sample_centers(reports)
    left, right = (describe(review_path.parent / choice / "edited.mp4", report, centers)
                   for choice, report in zip(CHOICES, reports, strict=True))
    return left - right


def read_feature_row(path):
    try:
        with path.open("rb") as stream:
            data = stream.read(FEATURE_ROW.size + CHECKSUM_BYTES + 1)
    except FileNotFoundError:
        return None
    payload, checksum = data[:FEATURE_ROW.size], data[FEATURE_ROW.size:]
    if len(data) != FEATURE_ROW.size + CHECKSUM_BYTES or hashlib.sha256(payload).digest() != checksum:
        return None
    values = FEATURE_ROW.unpack(payload)
    return torch.tensor(values, dtype=torch.float32) if all(map(math.isfinite, values)) else None


def valid_feature_row(row):
    return (isinstance(row, torch.Tensor) and row.shape == (FEATURE_ROW.size // 4,) and row.dtype == torch.float32
            and bool(torch.isfinite(row).all()))


def write_feature_row(path, row):
    if not valid_feature_row(row):
        raise ValueError("The critic produced an invalid rendered feature row")
    payload = FEATURE_ROW.pack(*row.tolist())
    with tempfile.TemporaryDirectory(dir=path.parent, prefix=".kiyoedit-features-") as folder:
        staging = Path(folder) / "row"
        staging.write_bytes(payload + hashlib.sha256(payload).digest())
        staging.replace(path)


def feature_input(item):
    inputs = [item.review["drafts"][choice][name] for choice in CHOICES
              for name in ("edited.mp4", "report.json")]
    return json.dumps(inputs).encode("ascii")


def feature_layout():
    functions = (video_info, sample_centers, input_args, read_window, window_features, describe, difference)
    definition = [REVIEW_FPS, MAX_WINDOWS, CHOICES, digest(Path(vision.__file__)),
                  *(getsource(function) for function in functions)]
    return hashlib.sha256(json.dumps(definition).encode("utf-8")).hexdigest()


def cached_difference(item, directory, signature):
    key = hashlib.sha256(signature + feature_input(item)).hexdigest()
    path = directory / (key + ".f32")
    row = read_feature_row(path)
    if row is None:
        row = difference(item.path)
        write_feature_row(path, row)
    return row


def prepare(entries, feature_cache=None, feature_table=None):
    if feature_cache is not None:
        feature_cache.mkdir(parents=True, exist_ok=True)
        modules = (__file__, vision.__file__, Path(__file__).with_name("cut_policy.py"))
        versions = [str(torch.__version__), *(digest(Path(path)) for path in modules)]
        signature = hashlib.sha256(command(["ffmpeg", "-version"]) + json.dumps(versions).encode("ascii")).digest()
    rows = {}
    for item in entries:
        if item.path not in rows:
            if feature_table is not None:
                key = hashlib.sha256(feature_input(item)).hexdigest()
                if key not in feature_table:
                    raise ValueError(f"The feature table is missing the pinned renders for {item.path}")
                rows[item.path] = feature_table[key]
            elif feature_cache is not None:
                rows[item.path] = cached_difference(item, feature_cache, signature)
            else:
                rows[item.path] = difference(item.path)
    return torch.stack([rows[item.path] for item in entries])


def export_features(labels, output, feature_cache=None):
    if output.exists() or not output.parent.is_dir():
        raise ValueError("Use a fresh feature table path in an existing directory")
    entries, _ = read_preferences(labels)
    rows = prepare(entries, feature_cache)
    records = {hashlib.sha256(feature_input(item)).hexdigest(): row.clone()
               for item, row in zip(entries, rows, strict=True)}
    if not all(map(valid_feature_row, records.values())):
        raise ValueError("The critic produced invalid rendered features")
    provenance = {"ffmpeg": command(["ffmpeg", "-version"]).decode(errors="replace").splitlines()[0],
                  "torch": str(torch.__version__)}
    save_checkpoint(output, {"schema": FEATURE_TABLE, "vision": vision.NAME, "layout": feature_layout(),
                             "provenance": provenance, "rows": records})
    return {"rows": len(records), "output": str(output), "provenance": provenance}


def load_features(path):
    state = torch.load(path, weights_only=True, map_location="cpu")
    if (state["schema"] != FEATURE_TABLE or state["vision"] != vision.NAME
            or state["layout"] != feature_layout()):
        raise ValueError("The feature table uses a different rendered-feature extractor")
    rows = state["rows"]
    if not isinstance(rows, dict) or not all(map(valid_feature_row, rows.values())):
        raise ValueError("The feature table contains invalid rendered features")
    return rows


def metrics(scores, entries):
    preferences = [(float(score), item.choice) for score, item in zip(scores, entries, strict=True)]
    decisive = [(score, choice) for score, choice in preferences if choice != "tie"]
    if not decisive:
        raise ValueError("Evaluation needs at least one decisive preference")
    correct = sum(score != 0. and ("A" if score > 0. else "B") == choice for score, choice in decisive)
    return {"votes": len(preferences), "decisive": len(decisive), "correct": correct,
            "accuracy": correct / len(decisive), "always_a_accuracy": sum(choice == "A" for _, choice in decisive) / len(decisive),
            "ties": len(preferences) - len(decisive), "undecided": sum(score == 0. for score, _ in decisive)}


def fit(train_paths, validation_paths, output, device, epochs, seed, feature_cache=None, *,
        zero_init=False, feature_table=None):
    if output.exists() or not output.parent.is_dir() or epochs < 1:
        raise ValueError("Use a fresh checkpoint path and at least one epoch")
    train, criterion = read_preferences(train_paths)
    validation, valid_criterion = read_preferences(validation_paths)
    if valid_criterion != criterion:
        raise ValueError("Training and validation criteria differ")
    first, second = identity(train), identity(validation)
    require_disjoint(first, second)
    decisive = [item for item in train if item.choice != "tie"]
    if len({item.path for item in decisive}) < 2:
        raise ValueError("Train on at least two distinct reviewed edits")
    train_rows = prepare(decisive, feature_cache, feature_table)
    validation_rows = prepare(validation, feature_cache, feature_table)
    # Mirror each vote so the position used to present an edit cannot enter the fit.
    scale = train_rows.square().mean(0).sqrt().clamp_min(.01)
    rows = torch.cat((train_rows, -train_rows)) / scale
    choices = torch.tensor([int(item.choice == "A") for item in decisive])
    targets = torch.cat((choices, 1 - choices))
    torch.manual_seed(seed)
    layer = nn.Linear(rows.size(1), 2)
    if zero_init:
        with torch.no_grad():
            layer.weight.zero_()
            layer.bias.zero_()
    seen_reviewers = sorted({item.reviewer for item in train + validation})
    with ExitStack() as resources:
        if device == "vulkan":
            from vulkan_training import SOFTMAX_SHADER, SoftmaxTraining, hardware_device
            wgpu, gpu, info = hardware_device()
            resources.callback(gpu.destroy)
            shader = gpu.create_shader_module(code=SOFTMAX_SHADER)
            trainer = SoftmaxTraining(wgpu, gpu, shader, rows, targets.tolist(), layer, rate=.025)
            resources.callback(trainer.close)
            hardware = info["device"]

            def step():
                return trainer.iterate(8)
        else:
            optimizer = torch.optim.AdamW(layer.parameters(), lr=.02)
            hardware = "CPU"

            def step():
                optimizer.zero_grad()
                loss = F.cross_entropy(layer(rows), targets)
                loss.backward()
                optimizer.step()
                return float(loss.detach())

        best, score = None, -1
        for epoch in range(1, epochs + 1):
            loss = step()
            weights = (layer.weight[1] - layer.weight[0]).detach().clone()
            report = metrics(validation_rows / scale @ weights, validation)
            print(json.dumps({"epoch": epoch, "loss": loss, "validation": report}), flush=True)
            if report["correct"] > score:
                score = report["correct"]
                best = {"schema": CHECKPOINT, "vision": vision.NAME, "criterion": criterion, "weights": weights,
                        "scale": scale, "device": hardware, "epoch": epoch, "validation": report,
                        "seen": {key: sorted(set(first[key]) | set(second[key])) for key in first},
                        "seen_reviewers": seen_reviewers}
    if zero_init:
        best["initialization"] = "zero"
    save_checkpoint(output, best)
    result = {"training_votes": len(train), "training_decisive": len(decisive),
              "validation": best["validation"], "device": hardware, "epoch": best["epoch"]}
    if zero_init:
        result["initialization"] = best["initialization"]
    return result


def load_critic(path):
    state = torch.load(path, weights_only=True, map_location="cpu")
    if state["schema"] != CHECKPOINT or state["vision"] != vision.NAME:
        raise ValueError("Unsupported Catchim draft critic checkpoint")
    return state


def evaluate(path, inputs, feature_cache=None, feature_table=None):
    state = load_critic(path)
    entries, criterion = read_preferences(inputs)
    if criterion != state["criterion"]:
        raise ValueError("Evaluation criterion differs from the checkpoint")
    require_disjoint(state["seen"], identity(entries))
    rows = prepare(entries, feature_cache, feature_table)
    scores = rows / state["scale"] @ state["weights"]
    return {"criterion": criterion, "learned": metrics(scores, entries),
            "lower_peak_motion": metrics(-rows[:, 1], entries),
            "reviewer_overlap": sorted(set(state["seen_reviewers"]) & {item.reviewer for item in entries}),
            "predictions": [{"project": item.review["project"], "choice": item.choice, "margin": float(score)}
                            for item, score in zip(entries, scores, strict=True)]}


def select(checkpoint, executable, review_path, output, size=None):
    reviewed = digest(review_path)
    state, review = load_critic(checkpoint), load_review(review_path)
    if review["criterion"] != state["criterion"]:
        raise ValueError("The review criterion differs from the trained checkpoint")
    score = float(difference(review_path) / state["scale"] @ state["weights"])
    if not math.isfinite(score) or score == 0.:
        raise ValueError("The critic did not find a preference between these drafts")
    return finalize_review(executable, review_path, "A" if score > 0 else "B", output, size,
                           {"type": "learned", "checkpoint_sha256": digest(checkpoint), "margin": score},
                           expected_digest=reviewed)


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    train = sub.add_parser("train")
    train.add_argument("--train", required=True, type=Path, action="append")
    train.add_argument("--validation", required=True, type=Path, action="append")
    train.add_argument("--output", required=True, type=Path)
    train.add_argument("--device", choices=("cpu", "vulkan"), default="cpu")
    train.add_argument("--epochs", type=int, default=14)
    train.add_argument("--seed", type=int, default=2026)
    train.add_argument("--zero-init", action="store_true",
                       help="Start both linear preference scores at zero")
    test = sub.add_parser("evaluate")
    test.add_argument("--checkpoint", required=True, type=Path)
    test.add_argument("--test", required=True, type=Path, action="append")
    for subcommand in (train, test):
        features = subcommand.add_mutually_exclusive_group()
        features.add_argument("--feature-cache", type=Path, metavar="DIRECTORY",
                              help="Reuse verified rendered audiovisual feature rows from this directory")
        features.add_argument("--feature-table", type=Path, metavar="FILE",
                              help="Use an exported table of matching rendered features")
    export = sub.add_parser("export-features")
    export.add_argument("--labels", type=Path, required=True, action="append")
    export.add_argument("--output", type=Path, required=True)
    export.add_argument("--feature-cache", type=Path)
    finish = sub.add_parser("select")
    finish.add_argument("--checkpoint", required=True, type=Path)
    finish.add_argument("--catchim", required=True, type=Path)
    finish.add_argument("--review", required=True, type=Path)
    finish.add_argument("--output-parent", required=True, type=Path)
    finish.add_argument("--size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
    args = parser.parse_args()
    try:
        if args.command == "train":
            rows = load_features(args.feature_table) if args.feature_table is not None else None
            result = fit(args.train, args.validation, args.output, args.device, args.epochs, args.seed,
                         args.feature_cache, zero_init=args.zero_init, feature_table=rows)
        elif args.command == "evaluate":
            rows = load_features(args.feature_table) if args.feature_table is not None else None
            result = evaluate(args.checkpoint, args.test, args.feature_cache, rows)
        elif args.command == "export-features":
            result = export_features(args.labels, args.output, args.feature_cache)
        else:
            result = str(select(args.checkpoint.resolve(strict=True), args.catchim.resolve(strict=True),
                                args.review.resolve(strict=True), args.output_parent.resolve(strict=True),
                                tuple(args.size) if args.size else None))
        print(json.dumps(result))
    except (OSError, ValueError, TypeError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit draft critic: {error}\n")


if __name__ == "__main__":
    main()
