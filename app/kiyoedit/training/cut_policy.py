"""Train and use the first KiyoEdit policy: rank split points in a video clip."""

import argparse
from dataclasses import dataclass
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
from torch import nn
from torch.nn import functional as F

import vision

TICKS = 120_000
AUDIO_RATE = 8_000
SIZE = 24
BANDS = 12
MAX_FRAMES = 1200
MAX_SECONDS = 30
FORMATS = "mov,mp4,m4a,3gp,3g2,mj2,matroska,webm,avi"
CHECKPOINT = "kiyoedit.cut-policy/1"
TASKS = ("split", "trim-start", "trim-end")
SCHEMA_ACTIONS = {"kiyoedit.split/1": "split", "kiyoedit.trim/1": "trim"}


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
    cut: int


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
    if event["operation"] == "split":
        if task != "split":
            return None
        start = integer(event["source_in_ticks"])
        duration = integer(event["duration_ticks"])
        offset = integer(event["cut_offset_ticks"])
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
        if task == "trim-start" and start < new_start < old_end and new_end == old_end:
            offset = new_start - start
        elif task == "trim-end" and new_start == start and start < new_end < old_end:
            offset = new_duration
        else:
            return None
    rate = event["fps"]
    fps = fps_ratio(rate["numerator"], rate["denominator"])
    project = event["project"]
    if not isinstance(project, str) or not project:
        raise ValueError("Invalid project ID")
    if not 0 < offset < duration or start < 0:
        raise ValueError("Cut leaves the recorded clip")
    frames, cut = frames_at(duration, fps), frames_at(offset, fps)
    if not 0 < cut < frames:
        raise ValueError("Cut rounds outside the clip at the recorded frame rate")
    media = Path(event["path"])
    if not media.is_absolute():
        raise ValueError("Expected an absolute media path")
    return Example(Segment(media, fps, start, frames), project, cut)


def read_labels(paths, task="split"):
    applied = []
    for path in paths:
        records = {}
        enabled = set()
        with path.open(encoding="utf-8") as stream:
            for line_number, line in enumerate(stream, 1):
                try:
                    event = json.loads(line)
                    schema = event["schema"]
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
                        enabled.add(key)
                    elif operation == "undo" and key in enabled:
                        enabled.remove(key)
                    elif operation == "redo" and key in records and key not in enabled:
                        enabled.add(key)
                    else:
                        raise ValueError("Invalid undo, redo or operation")
                except (KeyError, TypeError, ValueError) as error:
                    raise ValueError(f"{path}:{line_number}: {error}") from error
        applied.extend(example for key, example in records.items() if key in enabled and example is not None)
    if not applied:
        raise ValueError(f"No active recorded edits for {task}")
    return applied


def identity(examples, hashes):
    projects = {hashlib.sha256(example.project.encode()).hexdigest() for example in examples}
    sources = set()
    for example in examples:
        path = example.segment.path.resolve(strict=True)
        if not path.is_file():
            raise ValueError(f"Media must be a regular file: {path}")
        if path not in hashes:
            with path.open("rb") as stream:
                hashes[path] = hashlib.file_digest(stream, "sha256").hexdigest()
        sources.add(hashes[path])
    return {"projects": sorted(projects), "sources": sorted(sources)}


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


def command(args):
    result = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=False, timeout=120)
    if result.returncode:
        raise ValueError(f"{args[0]} failed: {result.stderr.decode(errors='replace')[:1000].strip()}")
    return result.stdout


def input_args(path):
    path = path.resolve(strict=True)
    if not path.is_file():
        raise ValueError(f"Media must be a regular file: {path}")
    return ["-protocol_whitelist", "file", "-format_whitelist", FORMATS, "-i", f"file:{path}"]


def frame_limit(fps):
    return min(MAX_FRAMES, int(MAX_SECONDS * fps))


def decode(segment, semantic=False):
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
        context = vision.context_deltas(video, stride=max(1, nearest(segment.fps / 4)))
        video = F.interpolate(video.float(), size=(SIZE, SIZE), mode="area").round().to(torch.uint8)
    else:
        context = torch.empty((len(video) - 1, 0))
    return video, audio, context


class CutPolicy(nn.Module):
    def __init__(self, semantic=False):
        super().__init__()
        self.semantic = semantic
        self.vision = nn.Sequential(
            nn.Conv2d(3, 12, 3, padding=1), nn.GELU(), nn.AvgPool2d(3),
            nn.Conv2d(12, 24, 3, padding=1), nn.GELU(), nn.AdaptiveAvgPool2d(2), nn.Flatten(),
        )
        self.audio = nn.Sequential(nn.Linear(BANDS, 16), nn.GELU())
        channels = 96 + 16 + (vision.CHANNELS if semantic else 0)
        self.rank = nn.Sequential(nn.Linear(channels, 32), nn.GELU(), nn.Linear(32, 1))

    def forward(self, frames, audio, context):
        vision = self.vision(frames.float() / 255.0)
        audio = self.audio(audio)
        delta = torch.cat(
            ((vision[1:] - vision[:-1]).abs(), (audio[1:] - audio[:-1]).abs(), context), dim=1
        )
        return self.rank(delta).squeeze(1)


def fit_window(example, rng):
    segment = example.segment
    limit = frame_limit(segment.fps)
    if segment.frames <= limit:
        return example
    first = max(0, example.cut - limit + 1)
    last = min(example.cut - 1, segment.frames - limit)
    start = int(torch.randint(first, last + 1, (), generator=rng))
    ticks = nearest(start * TICKS / segment.fps)
    return Example(Segment(segment.path, segment.fps, segment.start_ticks + ticks, limit), example.project, example.cut - start)


def prepare(examples, directory, rng, semantic=False):
    directory.mkdir()
    paths = []
    for index, example in enumerate(examples):
        example = fit_window(example, rng)
        features = decode(example.segment, semantic)
        path = directory / f"{index}.pt"
        torch.save((features, example.cut), path)
        paths.append(path)
    return paths


def boundary_scores(model, features):
    scores = model(*features)
    if not torch.isfinite(scores).all():
        raise ValueError("Policy generated non-finite scores")
    rgb = features[0].float()
    pixel_scores = (rgb[1:] - rgb[:-1]).abs().mean(dim=(1, 2, 3))
    return scores, pixel_scores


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
        features, target = torch.load(path, weights_only=True)
        scores, pixels = boundary_scores(model, features)
        comparisons.append((
            abs(int(scores.argmax()) + 1 - target),
            abs(len(features[0]) // 2 - target),
            abs(int(pixels.argmax()) + 1 - target),
        ))
    return measure(comparisons)


def train(train_logs, valid_logs, output, epochs, seed, semantic=False, task="split"):
    if output.exists():
        raise ValueError("Checkpoint path already exists")
    torch.manual_seed(seed)
    torch.use_deterministic_algorithms(True)
    generator = torch.Generator().manual_seed(seed)
    training, validation = read_labels(train_logs, task), read_labels(valid_logs, task)
    seen = validate_partitions(training, validation)
    model = CutPolicy(semantic)
    optimizer = torch.optim.AdamW(model.parameters(), lr=0.003)
    with tempfile.TemporaryDirectory(prefix="kiyoedit-prepare-") as temp:
        cache = Path(temp)
        train_paths = prepare(training, cache / "train", generator, semantic)
        val_paths = prepare(validation, cache / "validation", generator, semantic)
        initial = evaluate(model, val_paths)
        best = None
        for epoch in range(epochs):
            model.train()
            loss_sum = 0.0
            for index in torch.randperm(len(train_paths), generator=generator).tolist():
                features, cut = torch.load(train_paths[index], weights_only=True)
                optimizer.zero_grad()
                logits = model(*features)
                loss = F.cross_entropy(logits[None, :], torch.tensor([cut - 1]))
                loss.backward()
                optimizer.step()
                loss_sum += float(loss.detach())
            metrics = evaluate(model, val_paths)
            print(json.dumps({"epoch": epoch + 1, "loss": loss_sum / len(train_paths), **metrics}), flush=True)
            if best is None or metrics["mean_error_frames"] < best["validation"]["mean_error_frames"]:
                best = {"schema": CHECKPOINT, "task": task, "vision": vision.NAME if semantic else "rgb",
                        "weights": {key: value.clone() for key, value in model.state_dict().items()},
                        "epoch": epoch + 1, "initial_validation": initial, "validation": metrics,
                        "train_clips": len(train_paths), "seed": seed, "seen": seen}
    with tempfile.NamedTemporaryFile(dir=output.parent, prefix=".kiyoedit-", delete=False) as file:
        temp = file.name
        try:
            torch.save(best, file)
            file.close()
            os.link(temp, output)
        finally:
            os.unlink(temp)
    return {key: value for key, value in best.items() if key not in {"weights", "seen"}}


def load_model(checkpoint):
    state = torch.load(checkpoint, map_location="cpu", weights_only=True)
    if state["schema"] != CHECKPOINT:
        raise ValueError("Unsupported KiyoEdit checkpoint")
    if state.get("task", "split") not in TASKS:
        raise ValueError("Unsupported editing task in the checkpoint")
    backbone = state.get("vision", "rgb")
    if backbone not in ("rgb", vision.NAME):
        raise ValueError("Unsupported vision backbone in the checkpoint")
    model = CutPolicy(semantic=backbone == vision.NAME)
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


def test_checkpoint(checkpoint, test_logs):
    model, state = load_model(checkpoint)
    test = read_labels(test_logs, state.get("task", "split"))
    require_disjoint(state["seen"], identity(test, {}))
    comparisons = []
    for example in test:
        best, pixel = rank_segment(model, example.segment)
        comparisons.append((
            abs(best - example.cut),
            abs(example.segment.frames // 2 - example.cut),
            abs(pixel - example.cut),
        ))
    return measure(comparisons)


def suggest(checkpoint, segment):
    model, _ = load_model(checkpoint)
    cut, _ = rank_segment(model, segment)
    return cut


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

    def request(self, body, timeout=10):
        self.socket.settimeout(timeout)
        self.stream.write((json.dumps(envelope(body)) + "\n").encode())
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


def apply_desktop(checkpoint, address, clip_id, output=None, export_size=None):
    if output is not None:
        output = output.absolute()
        if output.suffix.lower() != ".mp4" or not output.parent.is_dir() or os.path.lexists(output):
            raise ValueError("Use a new .mp4 path in an existing directory")
    with DesktopClient(address) as client:
        if output is not None:
            capabilities = client.request({"type": "capabilities"})["result"]
            if "export.video" not in capabilities["requests"]:
                raise ValueError("This desktop build does not advertise native MP4 export")
        observation = client.request({"type": "timeline.inspect"})
        timeline = observation["result"]
        fps = fps_ratio(timeline["fps"]["numerator"], timeline["fps"]["denominator"])
        if timeline["ticks_per_second"] != TICKS:
            raise ValueError("Unexpected desktop timebase")
        if output is not None:
            canvas = timeline["canvas"]
            width, height = export_size or (canvas["width"] + canvas["width"] % 2,
                                           canvas["height"] + canvas["height"] % 2)
            if any(side < 2 or side > 4096 or side % 2 for side in (width, height)):
                raise ValueError("Choose even export dimensions between 2 and 4096")
        clip = next((c for track in timeline["tracks"] for c in track["clips"] if c["id"] == clip_id), None)
        if clip is None or clip["type"] != "video":
            raise ValueError("Select a video clip in the active scene")
        media = timeline["video_sources"].get(clip["media"])
        if media is None:
            raise ValueError("The selected clip's source file is unavailable")
        start, duration = clip["source_in_ticks"], clip["duration_ticks"]
        # The core validates strict interior again after checking the observed revision.
        segment = Segment(Path(media), fps, start, frames_at(duration, fps))
        model, state = load_model(checkpoint)
        at, _ = rank_segment(model, segment)
        action = edit_action(state.get("task", "split"), clip_id, segment, at, duration)
        response = client.request({"type": "actions.apply", "expected_revision": observation["revision"],
                                   "actions": [action]})
        result = {"action": action, "response": response}
        if output is not None:
            try:
                result["export"] = client.request(
                    {"type": "export.video", "expected_revision": response["revision"],
                     "path": str(output), "width": width, "height": height},
                    timeout=None,
                )
            except (OSError, ValueError) as error:
                raise ValueError(f"Edit committed at revision {response['revision']}. Export failed: {error}") from error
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
    evaluate_args = commands.add_parser("evaluate")
    evaluate_args.add_argument("--checkpoint", type=Path, required=True)
    evaluate_args.add_argument("--test", action="append", type=Path, required=True)
    apply = commands.add_parser("apply", help="Apply one inferred edit to the native editor on Unix")
    apply.add_argument("--checkpoint", type=Path, required=True)
    apply.add_argument("--socket", required=True)
    apply.add_argument("--clip", required=True)
    apply.add_argument("--export", type=Path, metavar="NEW_MP4", help="Export the edited native timeline")
    apply.add_argument("--export-size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
    args = parser.parse_args()
    try:
        if args.command == "train":
            if args.epochs < 1:
                raise ValueError("--epochs must be positive")
            result = train(args.train, args.validation, args.output, args.epochs, args.seed,
                           semantic=args.vision == "dinov2", task=args.task)
        elif args.command == "evaluate":
            result = test_checkpoint(args.checkpoint, args.test)
        else:
            if args.export_size is not None and args.export is None:
                raise ValueError("--export-size requires --export")
            result = apply_desktop(args.checkpoint, args.socket, args.clip, args.export, args.export_size)
        print(json.dumps(result))
    except (OSError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit: {error}\n")


if __name__ == "__main__":
    main()
