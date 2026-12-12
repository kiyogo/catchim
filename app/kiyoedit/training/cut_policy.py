"""Train, evaluate and run KiyoEdit video editing policies."""

import argparse
from contextlib import ExitStack, contextmanager
from dataclasses import asdict, dataclass
from fractions import Fraction
import hashlib
import json
import os
from pathlib import Path
import socket
import subprocess
import tempfile
import uuid

import torch
from torch.nn import functional as F

import vision
from policy_models import (
    ASSEMBLY_DECISIONS, BANDS, DECISIONS, EDIT_TASKS, CutPolicy, Decision, FeaturePolicy, JointPolicy, choose, decision_metrics,
)

TICKS = 120_000
AUDIO_RATE = 8_000
SIZE = 24
MAX_FRAMES = 1200
MAX_SECONDS = 30
FORMATS = "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi"
CHECKPOINT = "kiyoedit.cut-policy/1"
JOINT_CHECKPOINT = "kiyoedit.action-policy/1"
FEATURE_CHECKPOINT = "kiyoedit.feature-policy/1"
ORDER_SCHEMA = "kiyoedit.order/1"
MIX_SCHEMA = "kiyoedit.mix/1"
DUCK_SCHEMA = "kiyoedit.duck/1"
GRADE_SCHEMA = "kiyoedit.grade/1"
TRANSITION_SCHEMA = "kiyoedit.transition/1"
JOINT_TASKS = ("auto", "assemble")
TASKS = (*EDIT_TASKS, *JOINT_TASKS)
SCHEMA_ACTIONS = {"kiyoedit.split/1": "split", "kiyoedit.trim/1": "trim",
                  "kiyoedit.keep/1": "keep", "kiyoedit.drop/1": "drop"}
APPROVAL_SCHEMAS = frozenset((ORDER_SCHEMA, MIX_SCHEMA, DUCK_SCHEMA, GRADE_SCHEMA, TRANSITION_SCHEMA))
RECORDING_SCHEMAS = frozenset(SCHEMA_ACTIONS) | APPROVAL_SCHEMAS


def action_vocabulary(task):
    return ASSEMBLY_DECISIONS if task == "assemble" else DECISIONS


@dataclass(frozen=True)
class Segment:
    path: Path
    fps: Fraction
    start_ticks: int
    frames: int


@dataclass(frozen=True)
class Example:
    segment: Segment
    project: str
    decision: Decision
    scene: str

    @property
    def cut(self):
        return self.decision.cut


def integer(value):
    if type(value) is not int:
        raise ValueError("Expected a JSON integer")
    return value


def fps_ratio(numerator, denominator):
    numerator, denominator = integer(numerator), integer(denominator)
    if not 0 < denominator <= numerator <= 1_000_000 or numerator > 240 * denominator:
        raise ValueError("FPS must be between 1 and 240")
    return Fraction(numerator, denominator)


def nearest(value):
    return (2 * value.numerator + value.denominator) // (2 * value.denominator)


def frames_at(ticks, fps):
    return nearest(integer(ticks) * fps / TICKS)


def example_for(event, task):
    operation = event["operation"]
    if operation in ("split", "keep", "drop"):
        if operation == "drop" and task != "assemble":
            return None
        if task not in JOINT_TASKS and task != operation:
            return None
        start = integer(event["source_in_ticks"])
        duration = integer(event["duration_ticks"])
        offset = integer(event["cut_offset_ticks"]) if operation == "split" else None
        label = operation
    else:
        if task == "split":
            return None
        before, after = event["before"], event["after"]
        start = integer(before["source_in_ticks"])
        duration = integer(before["duration_ticks"])
        new_start = integer(after["source_in_ticks"])
        new_duration = integer(after["duration_ticks"])
        old_end, new_end = start + duration, new_start + new_duration
        if start < 0 or new_start < 0 or min(duration, new_duration) <= 0:
            raise ValueError("Invalid trim intervals")
        # Extension needs surrounding source that is absent from the observed clip.
        if start < new_start < old_end and new_end == old_end:
            label, offset = "trim-start", new_start - start
        elif new_start == start and start < new_end < old_end:
            label, offset = "trim-end", new_duration
        else:
            return None
        if task not in JOINT_TASKS and task != label:
            return None
    rate = event["fps"]
    fps = fps_ratio(rate["numerator"], rate["denominator"])
    project = event["project"]
    scene = event.get("scene", "")
    if not isinstance(project, str) or not project or not isinstance(scene, str):
        raise ValueError("Invalid project or scene ID")
    if duration <= 0 or start < 0 or (offset is not None and not 0 < offset < duration):
        raise ValueError("Invalid recorded source range")
    frames = frames_at(duration, fps)
    cut = frames_at(offset, fps) if offset is not None else None
    if frames < 2 or (cut is not None and not 0 < cut < frames):
        raise ValueError("Cut or clip falls outside the supported frame range")
    media = Path(event["path"])
    if not media.is_absolute():
        raise ValueError("Expected an absolute media path")
    return Example(Segment(media, fps, start, frames), project, Decision(label, cut), scene)


def read_labels(paths, task="split"):
    applied = []
    for path in paths:
        records = {}
        enabled = {}
        with path.open(encoding="utf-8") as stream:
            for line_number, line in enumerate(stream, 1):
                try:
                    event = json.loads(line)
                    schema = event["schema"]
                    if schema in APPROVAL_SCHEMAS:
                        continue
                    if schema not in SCHEMA_ACTIONS:
                        raise ValueError("Unsupported recorder schema")
                    event_id = event["event_id"]
                    if not isinstance(event_id, str) or not event_id:
                        raise ValueError("Invalid event ID")
                    key = (schema, event_id)
                    operation = event["operation"]
                    if operation == SCHEMA_ACTIONS[schema]:
                        if key in records:
                            raise ValueError("Duplicate edit ID")
                        records[key] = example_for(event, task)
                        enabled[key] = None
                    elif operation == "undo" and key in enabled:
                        del enabled[key]
                    elif operation == "redo" and key in records and key not in enabled:
                        enabled[key] = None
                    else:
                        raise ValueError("Invalid undo, redo or operation")
                except (KeyError, TypeError, ValueError) as error:
                    raise ValueError(f"{path}:{line_number}: {error}") from error
        keys = enabled if task in JOINT_TASKS else records
        applied.extend(records[key] for key in keys if key in enabled and records[key] is not None)
    if not applied:
        raise ValueError(f"No active recorded edits for {task}")
    if task in JOINT_TASKS:
        latest = {}
        for example in applied:
            latest[example.project, example.scene, example.segment] = example
        return list(latest.values())
    return applied


def partition_identity(projects, paths, hashes):
    projects = {hashlib.sha256(project.encode()).hexdigest() for project in projects}
    sources = set()
    for path in paths:
        path = path.resolve(strict=True)
        if not path.is_file():
            raise ValueError(f"Media must be a regular file: {path}")
        if path not in hashes:
            with path.open("rb") as stream:
                hashes[path] = hashlib.file_digest(stream, "sha256").hexdigest()
        sources.add(hashes[path])
    return {"projects": sorted(projects), "sources": sorted(sources)}


def identity(examples, hashes):
    return partition_identity((example.project for example in examples),
                              (example.segment.path for example in examples), hashes)


def require_disjoint(first, second):
    if set(first["projects"]) & set(second["projects"]):
        raise ValueError("Dataset partitions share a project")
    if set(first["sources"]) & set(second["sources"]):
        raise ValueError("Dataset partitions share media bytes")


def validate_partitions(train, validation):
    hashes = {}
    first, second = identity(train, hashes), identity(validation, hashes)
    require_disjoint(first, second)
    return {key: sorted(set(first[key]) | set(second[key])) for key in first}


def require_decisions(name, examples, task="auto"):
    counts = {decision: 0 for decision in action_vocabulary(task)}
    for example in examples:
        counts[example.decision.task] += 1
    missing = [decision for decision, count in counts.items() if not count]
    if missing:
        raise ValueError(f"{name} is missing explicit decisions for {', '.join(missing)}")
    return counts


def inspect_dataset(train_logs, validation_logs, test_logs, task="auto"):
    training = read_labels(train_logs, task)
    validation = read_labels(validation_logs, task)
    test = read_labels(test_logs, task)
    require_disjoint(validate_partitions(training, validation), identity(test, {}))
    return {name: require_decisions(name, examples, task) for name, examples in (
        ("train", training), ("validation", validation), ("test", test),
    )}


def command(args):
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False, timeout=120)
    if result.returncode:
        raise ValueError(f"{args[0]} failed: {result.stderr.decode(errors='replace')[:1000].strip()}")
    return result.stdout


def input_args(path, formats=FORMATS):
    path = path.resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"Media must be a regular file: {path}")
    return ["-protocol_whitelist", "file", "-format_whitelist", formats, "-i", f"file:{path}"]


def frame_limit(fps):
    return min(MAX_FRAMES, int(MAX_SECONDS * fps))


def decode(segment, semantic=False, include_appearance=False):
    if not 2 <= segment.frames <= frame_limit(segment.fps) or segment.start_ticks < 0:
        raise ValueError("Inference window must contain at least 2 frames and fit the model limit")
    location = input_args(segment.path)
    seek = f"{segment.start_ticks / TICKS:.8f}"
    duration = segment.frames / segment.fps
    rate = f"{segment.fps.numerator}/{segment.fps.denominator}"
    ffmpeg = ["ffmpeg", "-v", "error", "-xerror", "-nostdin", "-filter_threads", "1", "-ss", seek, *location]
    resolution = vision.SIZE if semantic else SIZE
    raw = command([
        *ffmpeg, "-map", "0:V:0", "-an", "-vf", f"fps={rate}:start_time=0,scale={resolution}:{resolution}:flags=area",
        "-frames:v", str(segment.frames), "-c:v", "rawvideo", "-threads:v", "1", "-pix_fmt", "rgb24",
        "-f", "rawvideo", "pipe:1",
    ])
    if len(raw) != segment.frames * resolution * resolution * 3:
        raise ValueError(f"Media ended before the requested video range: {segment.path}")
    video = torch.frombuffer(bytearray(raw), dtype=torch.uint8).reshape(-1, resolution, resolution, 3).permute(0, 3, 1, 2)
    probe = command(["ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
                     "stream=index", "-of", "csv=p=0", *location])
    audio = torch.zeros((segment.frames, BANDS))
    if probe.strip():
        wave = command([
            *ffmpeg, "-t", f"{float(duration):.8f}", "-map", "0:a:0", "-vn", "-ac", "1",
            "-af", f"aresample={AUDIO_RATE}:async=1:first_pts=0", "-f", "f32le", "pipe:1",
        ])
        if wave:
            signal = torch.frombuffer(bytearray(wave), dtype=torch.float32)
            window = nearest(Fraction(AUDIO_RATE, 1) / segment.fps)
            starts = torch.arange(segment.frames, dtype=torch.int64) * AUDIO_RATE * segment.fps.denominator
            starts = (starts + segment.fps.numerator // 2) // segment.fps.numerator
            last = int(starts[-1]) + window
            signal = F.pad(signal, (0, max(0, last - signal.numel())))
            framed = signal[starts[:, None] + torch.arange(window)] * torch.hann_window(window)
            fft = torch.fft.rfft(framed).abs() / window
            audio = F.adaptive_avg_pool1d(fft[:, None, :], BANDS).squeeze(1)
            audio = torch.log1p(audio * 100)
    if semantic:
        context = vision.context_deltas(video, max(1, nearest(segment.fps / 4)), include_appearance)
        video = F.interpolate(video.float(), size=(SIZE, SIZE), mode="area").round().to(torch.uint8)
    else:
        context = torch.empty((len(video) - 1, 0))
    return video, audio, context


def fit_window(example, rng):
    segment = example.segment
    limit = frame_limit(segment.fps)
    if segment.frames <= limit:
        return example
    first, last = 0, segment.frames - limit
    if example.cut is not None:
        first = max(first, example.cut - limit + 1)
        last = min(last, example.cut - 1)
    start = int(torch.randint(first, last + 1, (), generator=rng))
    ticks = nearest(start * TICKS / segment.fps)
    cut = None if example.cut is None else example.cut - start
    return Example(Segment(segment.path, segment.fps, segment.start_ticks + ticks, limit),
                   example.project, Decision(example.decision.task, cut), example.scene)


def prepare(examples, directory, rng, semantic=False, include_appearance=False):
    directory.mkdir()
    paths = []
    for index, example in enumerate(examples):
        example = fit_window(example, rng)
        features = decode(example.segment, semantic, include_appearance)
        path = directory / f"{index}.pt"
        torch.save((features, example.decision.task, example.cut), path)
        paths.append(path)
    return paths


def boundary_scores(model, features):
    scores = model(*features)
    if not torch.isfinite(scores).all():
        raise ValueError("Policy generated non-finite scores")
    return scores, rgb_boundary_scores(features[0])


def rgb_boundary_scores(frames):
    rgb = frames.float()
    return (rgb[1:] - rgb[:-1]).abs().mean(dim=(1, 2, 3))


def measure(comparisons):
    errors, midpoints, pixels = zip(*comparisons)
    return {
        "clips": len(errors),
        "mean_error_frames": sum(errors) / len(errors),
        "within_two_frames": sum(error <= 2 for error in errors) / len(errors),
        "midpoint_mean_error_frames": sum(midpoints) / len(midpoints),
        "pixel_delta_mean_error_frames": sum(pixels) / len(pixels),
    }


@torch.inference_mode()
def evaluate(model, paths):
    comparisons = []
    model.eval()
    for path in paths:
        features, _, target = torch.load(path, weights_only=True)
        scores, pixels = boundary_scores(model, features)
        comparisons.append((
            abs(int(scores.argmax()) + 1 - target),
            abs(len(features[0]) // 2 - target),
            abs(int(pixels.argmax()) + 1 - target),
        ))
    return measure(comparisons)


def train(train_logs, valid_logs, output, epochs, seed, semantic=False, task="split", device="cpu",
          balance_actions=False):
    if output.exists():
        raise ValueError("Checkpoint path already exists")
    if device not in ("cpu", "vulkan") or (device == "vulkan" and task not in JOINT_TASKS):
        raise ValueError("Vulkan training requires --task auto or --task assemble")
    if balance_actions and device != "vulkan":
        raise ValueError("--balance-actions requires --device vulkan")
    torch.manual_seed(seed)
    torch.use_deterministic_algorithms(True)
    generator = torch.Generator().manual_seed(seed)
    training, validation = read_labels(train_logs, task), read_labels(valid_logs, task)
    seen = validate_partitions(training, validation)
    joint = task in JOINT_TASKS
    action_weights = None
    if joint:
        counts = require_decisions("train", training, task)
        require_decisions("validation", validation, task)
        if balance_actions:
            action_weights = torch.tensor([1 / counts[kind] for kind in action_vocabulary(task)])
    if device == "vulkan":
        schema, model = FEATURE_CHECKPOINT, FeaturePolicy(semantic, action_vocabulary(task))
    elif joint:
        schema, model = JOINT_CHECKPOINT, JointPolicy(semantic, action_vocabulary(task))
    else:
        schema, model = CHECKPOINT, CutPolicy(semantic)
    with tempfile.TemporaryDirectory(prefix="kiyoedit-prepare-") as temp, ExitStack() as resources:
        cache = Path(temp)
        include_appearance = joint and model.appearance
        train_paths = prepare(training, cache / "train", generator, semantic, include_appearance)
        if joint:
            val_paths = prepare_joint_validation(validation, cache / "validation", semantic, include_appearance)
            validate = evaluate_joint
        else:
            val_paths = prepare(validation, cache / "validation", generator, semantic)
            validate = evaluate
        if device == "vulkan":
            from vulkan_training import VulkanTrainer

            trainer = VulkanTrainer(model, train_paths, action_weights)
            resources.callback(trainer.close)
            training_device = {"backend": "Vulkan", "name": trainer.adapter["device"],
                               "driver": trainer.adapter["description"]}
            train_epoch = trainer.epoch
        else:
            training_device = {"backend": "PyTorch", "name": "CPU"}
            optimizer = torch.optim.AdamW(model.parameters(), lr=0.003)

            def train_epoch():
                return torch_epoch(model, optimizer, train_paths, generator)

        initial = validate(model, val_paths)
        best = None
        for epoch in range(epochs):
            loss = train_epoch()
            metrics = validate(model, val_paths)
            print(json.dumps({"epoch": epoch + 1, "loss": loss, "device": training_device, **metrics}), flush=True)
            score = (metrics["correct_action_within_two_frames"], -metrics["false_edit_rate_on_keep"]) if joint else (
                -metrics["mean_error_frames"],)
            if best is None or score > best_score:
                best_score = score
                best = {"schema": schema, "task": task, "vision": vision.NAME if semantic else "rgb",
                        "weights": {key: value.clone() for key, value in model.state_dict().items()},
                        "epoch": epoch + 1, "initial_validation": initial, "validation": metrics,
                        "train_clips": len(train_paths), "seed": seed, "seen": seen, "device": training_device}
                if balance_actions:
                    best["action_loss"] = "inverse_class_frequency"
    save_checkpoint(output, best)
    return {key: value for key, value in best.items() if key not in {"weights", "seen"}}


def save_checkpoint(output, state):
    with tempfile.NamedTemporaryFile(dir=output.parent, prefix=".kiyoedit-", delete=False) as file:
        temp = file.name
        try:
            torch.save(state, file)
            file.close()
            os.link(temp, output)
        finally:
            os.unlink(temp)


def torch_epoch(model, optimizer, paths, generator):
    model.train()
    loss_sum = 0.0
    for index in torch.randperm(len(paths), generator=generator).tolist():
        features, label, cut = torch.load(paths[index], weights_only=True)
        optimizer.zero_grad()
        if isinstance(model, JointPolicy):
            loss = model.loss(features, Decision(label, cut))
        else:
            logits = model(*features)
            loss = F.cross_entropy(logits[None, :], torch.tensor([cut - 1]))
        loss.backward()
        optimizer.step()
        loss_sum += float(loss.detach())
    return loss_sum / len(paths)


def load_model(checkpoint):
    state = torch.load(checkpoint, map_location="cpu", weights_only=True)
    task = state.get("task", "split")
    schema = state["schema"]
    if (schema, task) not in {(CHECKPOINT, edit) for edit in EDIT_TASKS} | {
        (kind, joint_task) for kind in (JOINT_CHECKPOINT, FEATURE_CHECKPOINT) for joint_task in JOINT_TASKS
    }:
        raise ValueError("Unsupported KiyoEdit checkpoint or editing task")
    backbone = state.get("vision", "rgb")
    if backbone not in ("rgb", vision.NAME):
        raise ValueError("Unsupported vision backbone in the checkpoint")
    policy = {CHECKPOINT: CutPolicy, JOINT_CHECKPOINT: JointPolicy, FEATURE_CHECKPOINT: FeaturePolicy}[schema]
    if task in JOINT_TASKS:
        model = policy(semantic=backbone == vision.NAME, decisions=action_vocabulary(task))
    else:
        model = policy(semantic=backbone == vision.NAME)
    model.load_state_dict(state["weights"])
    model.eval()
    return model, state


def windows(segment):
    if segment.frames < 2 or segment.start_ticks < 0:
        raise ValueError("Clip must contain at least 2 frames at a nonnegative source offset")
    limit = frame_limit(segment.fps)
    context = min(limit // 4, nearest(segment.fps))
    start, first_boundary = 0, 1
    while True:
        end = min(start + limit, segment.frames)
        final = end == segment.frames
        after_boundary = end if final else end - context
        seek = segment.start_ticks + nearest(start * TICKS / segment.fps)
        yield (
            Segment(segment.path, segment.fps, seek, end - start),
            first_boundary,
            slice(first_boundary - start - 1, after_boundary - start - 1),
        )
        if final:
            break
        first_boundary = after_boundary
        start = end - 2 * context


@torch.inference_mode()
def rank_segment(model, segment):
    best_score, pixel_score = float("-inf"), float("-inf")
    best_frame, pixel_frame = None, None
    for window, first, keep in windows(segment):
        scores, pixels = boundary_scores(model, decode(window, model.semantic))
        value, index = scores[keep].max(dim=0)
        if float(value) > best_score:
            best_score, best_frame = float(value), first + int(index)
        value, index = pixels[keep].max(dim=0)
        if float(value) > pixel_score:
            pixel_score, pixel_frame = float(value), first + int(index)
    return best_frame, pixel_frame


def decoded_windows(segment, semantic, include_appearance=False):
    for window, first, keep in windows(segment):
        yield decode(window, semantic, include_appearance), first, keep


def prepare_joint_validation(examples, directory, semantic, include_appearance=False):
    directory.mkdir()
    prepared = []
    for index, example in enumerate(examples):
        paths = []
        for offset, (features, first, keep) in enumerate(decoded_windows(example.segment, semantic, include_appearance)):
            path = directory / f"{index}-{offset}.pt"
            torch.save((features, first, keep.start, keep.stop), path)
            paths.append(path)
        prepared.append((example.decision, paths))
    return prepared


def cached_windows(paths):
    for path in paths:
        features, first, start, stop = torch.load(path, weights_only=True)
        yield features, first, slice(start, stop)


def evaluate_joint(model, prepared):
    model.eval()
    pairs = ((decision, decide_windows(model, cached_windows(paths))) for decision, paths in prepared)
    return decision_metrics(pairs, model.decisions)


@torch.inference_mode()
def score_windows(model, features_by_window):
    total = 0
    peak = summation = None
    best_scores = torch.full((len(EDIT_TASKS),), float("-inf"))
    best_frames = torch.zeros((len(EDIT_TASKS),), dtype=torch.int64)
    for features, first, keep in features_by_window:
        evidence = model.encode(*features)[keep]
        scores = model.rank(evidence)
        if not torch.isfinite(scores).all():
            raise ValueError("Policy generated non-finite boundary scores")
        values, offsets = scores.max(0)
        improve = values > best_scores
        best_scores = torch.where(improve, values, best_scores)
        best_frames = torch.where(improve, first + offsets, best_frames)
        window_peak = evidence.amax(0)
        peak = window_peak if peak is None else torch.maximum(peak, window_peak)
        window_sum = evidence.sum(0)
        summation = window_sum if summation is None else summation + window_sum
        total += len(evidence)
    return model.classify(summation / total, peak), best_frames


def decide_windows(model, features_by_window):
    return choose(*score_windows(model, features_by_window), decisions=model.decisions)


def decide_segment(model, segment):
    return decide_windows(model, decoded_windows(segment, model.semantic, model.appearance))


def test_checkpoint(checkpoint, test_logs):
    model, state = load_model(checkpoint)
    task = state.get("task", "split")
    test = read_labels(test_logs, task)
    require_disjoint(state["seen"], identity(test, {}))
    if task in JOINT_TASKS:
        require_decisions("test", test, task)
        pairs = ((example.decision, decide_segment(model, example.segment)) for example in test)
        return decision_metrics(pairs, model.decisions)
    comparisons = []
    for example in test:
        best, pixel = rank_segment(model, example.segment)
        comparisons.append((
            abs(best - example.cut),
            abs(example.segment.frames // 2 - example.cut),
            abs(pixel - example.cut),
        ))
    return measure(comparisons)


def predict(checkpoint, segment):
    model, state = load_model(checkpoint)
    return predict_segment(model, state.get("task", "split"), segment)


def predict_segment(model, task, segment):
    if task in JOINT_TASKS:
        return decide_segment(model, segment)
    cut, _ = rank_segment(model, segment)
    return Decision(task, cut)


def suggest(checkpoint, segment):
    return predict(checkpoint, segment).cut


class DesktopClient:
    def __init__(self, address):
        self.socket = socket.socket(socket.AF_UNIX)
        self.socket.settimeout(10)
        try:
            self.socket.connect(address)
            self.stream = self.socket.makefile("rwb")
        except BaseException:
            self.socket.close()
            raise

    @classmethod
    @contextmanager
    def session(cls, address_or_client):
        if isinstance(address_or_client, cls):
            yield address_or_client
        else:
            with cls(address_or_client) as client:
                yield client

    def request(self, body, timeout=10, limit=None):
        self.socket.settimeout(timeout)
        line = (json.dumps(envelope(body), separators=(",", ":")) + "\n").encode()
        if limit is not None and len(line) > limit:
            raise ValueError("The proposed edits exceed the desktop message size. Select fewer clips.")
        self.stream.write(line)
        self.stream.flush()
        response = json.loads(self.stream.readline())
        if response.get("protocol") != "VECP" or response.get("version") != "0.1":
            raise ValueError("Unexpected VECP response")
        if "error" in response:
            raise ValueError(f"{response['error']['code']}: {response['error']['message']}")
        return response

    def __enter__(self):
        return self

    def __exit__(self, *_):
        self.stream.close()
        self.socket.close()


def envelope(body):
    return {"protocol": "VECP", "version": "0.1", "request": body}


def split_action(clip, cut):
    return {"type": "timeline.split", "clip": clip, "at": cut, "right": "kiyo-" + uuid.uuid4().hex}


def edit_action(task, clip, segment, cut, duration_ticks):
    if task == "drop" and cut is None:
        return {"type": "timeline.delete", "clip": clip}
    if task not in EDIT_TASKS or not 0 < cut < segment.frames:
        raise ValueError("An edit needs a supported action and an interior frame")
    if task == "split":
        return split_action(clip, cut)

    fps = segment.fps
    source_in = segment.start_ticks
    source_out = source_in + duration_ticks
    start_frame = frames_at(source_in, fps)
    end_frame = frames_at(source_out, fps)
    # Keep the unedited edge within the original range even if the source was
    # placed off-frame in the native editor.
    if nearest(start_frame * TICKS / fps) < source_in:
        start_frame += 1
    if nearest(end_frame * TICKS / fps) > source_out:
        end_frame -= 1
    boundary = frames_at(source_in + nearest(cut * TICKS / fps), fps)
    if task == "trim-start":
        start_frame = max(start_frame, boundary)
    else:
        end_frame = min(end_frame, boundary)
    if start_frame >= end_frame:
        raise ValueError("The predicted trim leaves no whole frame in the selected clip")
    return {"type": "timeline.trim", "clip": clip, "source": {"start": start_frame, "end": end_frame}}


def desktop_targets(timeline, fps, clip_id, scene):
    clips = {clip["id"]: (track, clip) for track in timeline["tracks"] for clip in track["clips"]}
    if scene:
        ids = [ident for ident, (_, clip) in clips.items() if clip["type"] == "video"]
    elif clip_id is not None:
        ids = [clip_id] if isinstance(clip_id, str) else clip_id
    else:
        if "selected_clips" not in timeline:
            raise ValueError("This desktop build requires an explicit --clip ID")
        ids = timeline["selected_clips"]
    if len(set(ids)) != len(ids):
        raise ValueError("Choose each target clip only once")

    targets, skipped = [], []
    for ident in ids:
        track, clip = clips.get(ident, (None, None))
        if clip is None or clip["type"] != "video":
            raise ValueError(f"{ident}: choose a video clip in the active scene")
        media = timeline["video_sources"].get(clip["media"])
        start, duration = clip["source_in_ticks"], clip["duration_ticks"]
        frames = frames_at(duration, fps)
        if track.get("locked", False):
            reason = "Track is locked"
        elif not clip.get("plain_video", True):
            reason = "Inference requires forward 1x video without keyframes"
        elif media is None or not Path(media).is_file():
            reason = "Source file is unavailable"
        elif start < 0 or frames < 2:
            reason = "Clip must contain at least two frames at a nonnegative source offset"
        else:
            targets.append((ident, Segment(Path(media), fps, start, frames), duration))
            continue
        if not scene:
            raise ValueError(f"{ident}: {reason}")
        skipped.append({"clip": ident, "reason": reason})
    if not targets:
        raise ValueError("No supported video clips found in the requested selection or scene")
    return targets, skipped


def desktop_output_paths(output, project_output):
    if output is not None:
        output = output.absolute()
        if output.suffix.lower() != ".mp4" or not output.parent.is_dir() or os.path.lexists(output):
            raise ValueError("Use a new .mp4 path in an existing directory")
    if project_output is not None:
        project_output = project_output.absolute()
        if (project_output.suffix.lower() not in (".catchim", ".json")
                or not project_output.parent.is_dir() or os.path.lexists(project_output)):
            raise ValueError("Use a new .catchim or .json path in an existing directory")
    return output, project_output


def apply_desktop(checkpoint, address, clip_id=None, output=None, export_size=None,
                  scene=False, close_gaps=False, project_output=None):
    if scene and clip_id is not None:
        raise ValueError("Choose the active scene or explicit clip IDs")
    output, project_output = desktop_output_paths(output, project_output)
    with DesktopClient.session(address) as client:
        capabilities = client.request({"type": "capabilities"})["result"]
        if output is not None and "export.video" not in capabilities["requests"]:
            raise ValueError("This desktop build does not advertise native MP4 export")
        if project_output is not None and "project.save" not in capabilities["requests"]:
            raise ValueError("This desktop build does not advertise project saving")
        if close_gaps and "timeline.close_gaps" not in capabilities["actions"]:
            raise ValueError("This desktop build does not advertise timeline gap closure")
        observation = client.request({"type": "timeline.inspect"})
        timeline = observation["result"]
        fps = fps_ratio(timeline["fps"]["numerator"], timeline["fps"]["denominator"])
        if timeline["ticks_per_second"] != TICKS:
            raise ValueError("Unexpected desktop timebase")
        dimensions = export_dimensions(timeline, export_size) if output is not None else None

        targets, skipped = desktop_targets(timeline, fps, clip_id, scene)
        model, state = load_model(checkpoint)
        task = state.get("task", "split")
        if task == "assemble" and "timeline.delete" not in capabilities["actions"]:
            raise ValueError("This desktop build does not advertise clip deletion")
        decisions = []
        for ident, segment, duration in targets:
            decision = predict_segment(model, task, segment)
            action = None if decision.task == "keep" else edit_action(
                decision.task, ident, segment, decision.cut, duration,
            )
            decisions.append({"clip": ident, "decision": asdict(decision), "action": action})

        if scene and all(item["decision"]["task"] == "drop" for item in decisions):
            raise ValueError("The model would drop every eligible clip. Choose clips explicitly to apply those removals.")
        actions = [item["action"] for item in decisions if item["action"] is not None]
        if close_gaps:
            actions.append({"type": "timeline.close_gaps"})
        revision = observation["revision"]
        if len(decisions) == 1 and not scene:
            result = {"decision": decisions[0]["decision"], "action": decisions[0]["action"]}
        else:
            result = {"decisions": decisions, "skipped": skipped}
        if actions:
            if len(actions) > capabilities["max_batch"]:
                raise ValueError("The proposed edits exceed the desktop transaction limit. Select fewer clips.")
            response = client.request({"type": "actions.apply", "expected_revision": revision, "actions": actions},
                                      limit=capabilities.get("max_line_bytes"))
            revision = response["revision"]
            result["response"] = response
            if close_gaps:
                action_result = response["result"]
                result["close_gaps"] = action_result["actions"][-1] if len(actions) > 1 else action_result
        elif client.request({"type": "timeline.inspect"})["revision"] != revision:
            raise ValueError("The desktop timeline changed during inference. Reinspect and retry.")
        result["revision"] = revision
        return publish_desktop(client, result, observation["revision"], project_output, output, dimensions)


def export_dimensions(timeline, export_size=None):
    canvas = timeline["canvas"]
    width, height = export_size or (canvas["width"] + canvas["width"] % 2, canvas["height"] + canvas["height"] % 2)
    if any(side < 2 or side > 4096 or side % 2 for side in (width, height)):
        raise ValueError("Choose even export dimensions between 2 and 4096")
    return width, height


def publish_desktop(client, result, original_revision, project_output, output, dimensions):
    revision = result["revision"]
    outcome = "Edits committed" if revision != original_revision else "Timeline kept"

    if project_output is not None:
        try:
            result["project"] = client.request({"type": "project.save", "expected_revision": revision,
                                                "path": str(project_output)})
        except (OSError, ValueError) as error:
            raise ValueError(f"{outcome} at revision {revision}. Project save failed: {error}") from error
    if output is not None:
        try:
            result["export"] = client.request(
                {"type": "export.video", "expected_revision": revision,
                 "path": str(output), "width": dimensions[0], "height": dimensions[1]},
                timeout=None,
            )
        except (OSError, ValueError) as error:
            if project_output is not None:
                outcome = f"Project copy saved to {project_output}"
            raise ValueError(f"{outcome} at revision {revision}. Export failed: {error}") from error
    return result


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    train_args = commands.add_parser("train")
    train_args.add_argument("--train", action="append", type=Path, required=True)
    train_args.add_argument("--validation", action="append", type=Path, required=True)
    train_args.add_argument("--output", type=Path, required=True)
    train_args.add_argument("--epochs", type=int, default=8)
    train_args.add_argument("--seed", type=int, default=2026)
    train_args.add_argument("--vision", choices=("rgb", "dinov2"), default="rgb")
    train_args.add_argument("--task", choices=TASKS, default="split")
    train_args.add_argument("--device", choices=("cpu", "vulkan"), default="cpu",
                            help="Use hardware Vulkan classifiers for Auto or Assemble")
    train_args.add_argument("--balance-actions", action="store_true",
                            help="Weight Vulkan action loss by inverse training class frequency")
    evaluate_args = commands.add_parser("evaluate")
    evaluate_args.add_argument("--checkpoint", type=Path, required=True)
    evaluate_args.add_argument("--test", action="append", type=Path, required=True)
    inspect_args = commands.add_parser("inspect-dataset", help="Check action coverage and source separation")
    inspect_args.add_argument("--task", choices=JOINT_TASKS, default="auto")
    inspect_args.add_argument("--train", action="append", type=Path, required=True)
    inspect_args.add_argument("--validation", action="append", type=Path, required=True)
    inspect_args.add_argument("--test", action="append", type=Path, required=True)
    apply = commands.add_parser("apply", help="Run decisions on native Qt clips on Unix")
    apply.add_argument("--checkpoint", type=Path, required=True)
    apply.add_argument("--socket", required=True)
    target = apply.add_mutually_exclusive_group()
    target.add_argument("--clip", action="append", help="Use explicit clip IDs instead of the current selection")
    target.add_argument("--scene", action="store_true", help="Run on all supported clips in the active scene")
    apply.add_argument("--close-gaps", action="store_true", help="Close intervals empty across every track after editing")
    apply.add_argument("--export", type=Path, metavar="NEW_MP4", help="Export the edited native timeline")
    apply.add_argument("--save-project", type=Path, metavar="NEW_PROJECT", help="Save an editable Catchim project copy")
    apply.add_argument("--export-size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
    args = parser.parse_args()
    try:
        if args.command == "train":
            if args.epochs < 1:
                raise ValueError("--epochs must be positive")
            result = train(args.train, args.validation, args.output, args.epochs, args.seed,
                           semantic=args.vision == "dinov2", task=args.task, device=args.device,
                           balance_actions=args.balance_actions)
        elif args.command == "evaluate":
            result = test_checkpoint(args.checkpoint, args.test)
        elif args.command == "inspect-dataset":
            result = inspect_dataset(args.train, args.validation, args.test, args.task)
        else:
            if args.export_size is not None and args.export is None:
                raise ValueError("--export-size requires --export")
            result = apply_desktop(args.checkpoint, args.socket, args.clip, args.export, args.export_size,
                                   args.scene, args.close_gaps, args.save_project)
        print(json.dumps(result))
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit: {error}\n")


if __name__ == "__main__":
    main()
