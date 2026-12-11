"""Learn directed shot adjacency from approved Catchim timeline orders."""

import argparse
from contextlib import ExitStack
from dataclasses import dataclass
import json
from pathlib import Path
import random
import subprocess

import torch
from torch import nn
from torch.nn import functional as F

import vision
from cut_policy import (
    ORDER_SCHEMA, RECORDING_SCHEMAS, TICKS, DesktopClient, Segment, decode, desktop_output_paths,
    export_dimensions, fps_ratio, frames_at, integer, nearest, partition_identity,
    publish_desktop, require_disjoint, save_checkpoint,
)

CHECKPOINT = "kiyoedit.sequence-policy/1"
MAX_SHOTS = 8


@dataclass(frozen=True)
class OrderExample:
    project: str
    segments: tuple[Segment, ...]


def order_segment(path, source_in, duration, fps):
    path = Path(path)
    source_in = integer(source_in)
    frames = frames_at(duration, fps)
    if not path.is_absolute() or source_in < 0 or frames < 2:
        raise ValueError("Order needs an absolute source path and at least two frames")
    return Segment(path, fps, source_in, frames)


def read_orders(paths):
    latest = {}
    for path in paths:
        with path.open(encoding="utf-8") as stream:
            for number, line in enumerate(stream, 1):
                try:
                    event = json.loads(line)
                    if event["schema"] in RECORDING_SCHEMAS and event["schema"] != ORDER_SCHEMA:
                        continue
                    if event["schema"] != ORDER_SCHEMA or event["operation"] != "order":
                        raise ValueError("Unsupported order label")
                    project, scene = event["project"], event["scene"]
                    if any(not isinstance(item, str) or not item for item in (project, scene, event["event_id"])):
                        raise ValueError("An order label needs project, scene and event IDs")
                    fps = fps_ratio(event["fps"]["numerator"], event["fps"]["denominator"])
                    clips = event["clips"]
                    if not isinstance(clips, list) or not 2 <= len(clips) <= MAX_SHOTS:
                        raise ValueError(f"Order needs between two and {MAX_SHOTS} clips")
                    ids = [item["clip"] for item in clips]
                    if any(not isinstance(ident, str) or not ident for ident in ids) or len(set(ids)) != len(ids):
                        raise ValueError("Order clip IDs must be unique strings")
                    segments = tuple(order_segment(item["path"], item["source_in_ticks"], item["duration_ticks"], fps)
                                     for item in clips)
                    latest[project, scene] = OrderExample(project, segments)
                except (KeyError, TypeError, ValueError) as error:
                    raise ValueError(f"{path}:{number}: {error}") from error
    if not latest:
        raise ValueError("No approved scene orders found")
    return list(latest.values())


def order_identity(samples, hashes):
    return partition_identity((item.project for item in samples),
                              (segment.path for item in samples for segment in item.segments), hashes)


def shot_edges(segment):
    # Decode only the two ends of long shots. Their order and identity never enter the model.
    width = min(segment.frames, max(2, nearest(segment.fps / 2)))
    tail_start = segment.start_ticks + nearest((segment.frames - width) * TICKS / segment.fps)
    head = decode(Segment(segment.path, segment.fps, segment.start_ticks, width), True, True)
    tail = decode(Segment(segment.path, segment.fps, tail_start, width), True, True) if tail_start != segment.start_ticks else head
    edges = []
    for side, (rgb, audio, context) in zip((slice(0, 2), slice(-2, None)), (head, tail), strict=True):
        thumbnail = F.adaptive_avg_pool2d(rgb[side].float().mean(0) / 255, (6, 6)).flatten()
        appearance = context[side, vision.CHANNELS:].mean(0)
        edges.append((thumbnail, audio[side].mean(0), appearance))
    return edges


def pair_features(segments):
    heads, tails = zip(*(shot_edges(segment) for segment in segments), strict=True)
    rgb, sound, appearance = [
        (torch.stack(before)[:, None, :] - torch.stack(after)[None, :, :]).abs()
        for before, after in zip(zip(*tails, strict=True), zip(*heads, strict=True), strict=True)
    ]
    distances = [torch.stack((delta.mean(-1), delta.square().mean(-1).sqrt(), delta.amax(-1)), dim=-1)
                 for delta in (rgb, sound, appearance)]
    return torch.cat((*distances, sound), dim=-1), -rgb.mean(-1)


def best_order(scores):
    """Highest-scoring path that uses every shot, with stable ties."""
    n = len(scores)
    if scores.shape != (n, n) or not 2 <= n <= MAX_SHOTS or not torch.isfinite(scores).all():
        raise ValueError("Invalid directed shot scores")
    weights = scores.tolist()
    full = (1 << n) - 1
    paths = {(1 << i, i): (0.0, (i,)) for i in range(n)}
    for mask in range(1, full):
        for end in range(n):
            if (mask, end) not in paths:
                continue
            score, order = paths[mask, end]
            for next_shot in range(n):
                if mask & 1 << next_shot:
                    continue
                key = mask | 1 << next_shot, next_shot
                candidate = score - weights[end][next_shot], (*order, next_shot)
                if key not in paths or candidate < paths[key]:
                    paths[key] = candidate
    return min(paths[full, end] for end in range(n))[1]


def directed_scores(layer, features, center, scale):
    with torch.no_grad():
        logits = layer((features - center) / scale)
        return logits[..., 1] - logits[..., 0]


def summarize(predictions):
    complete = edges = expected_edges = 0
    for predicted in predictions:
        reference = tuple(range(len(predicted)))
        complete += predicted == reference
        edges += sum(right == left + 1 for left, right in zip(predicted, predicted[1:]))
        expected_edges += len(reference) - 1
    return {"scenes": len(predictions), "exact_scenes": complete, "correct_edges": edges,
            "reference_edges": expected_edges, "edge_recall": edges / expected_edges}


def evaluate_prepared(layer, prepared, center, scale, seed):
    rng = random.Random(seed)
    learned, rgb, shuffled = [], [], []
    for features, rgb_scores in prepared:
        permutation = rng.sample(range(len(features)), len(features))
        for scores, predictions in ((directed_scores(layer, features, center, scale), learned), (rgb_scores, rgb)):
            indices = best_order(scores[permutation][:, permutation])
            predictions.append(tuple(permutation[i] for i in indices))
        shuffled.append(tuple(permutation))
    return {"learned": summarize(learned), "rgb": summarize(rgb), "shuffled": summarize(shuffled)}


def training_rows(prepared):
    rows, labels = [], []
    for features, _ in prepared:
        for i in range(len(features)):
            for j in range(len(features)):
                if i != j:
                    rows.append(features[i, j])
                    labels.append(int(j == i + 1))
    return torch.stack(rows), labels


def train(train_paths, validation_paths, output, epochs, seed, device):
    if output.exists() or not output.parent.is_dir():
        raise ValueError("Use a new checkpoint path in an existing directory")
    torch.manual_seed(seed)
    training, validation = read_orders(train_paths), read_orders(validation_paths)
    hashes = {}
    seen = order_identity(training, hashes)
    valid = order_identity(validation, hashes)
    require_disjoint(seen, valid)
    seen = {key: sorted(set(seen[key]) | set(valid[key])) for key in seen}
    rows, labels = training_rows([pair_features(item.segments) for item in training])
    prepared = [pair_features(item.segments) for item in validation]
    center, scale = rows.mean(0), rows.std(0, unbiased=False).clamp_min(0.005)
    rows = (rows - center) / scale
    layer = nn.Linear(rows.size(1), 2)
    with ExitStack() as resources:
        if device == "vulkan":
            from vulkan_training import SOFTMAX_SHADER, SoftmaxTraining, hardware_device

            wgpu, adapter, info = hardware_device()
            resources.callback(adapter.destroy)
            shader = adapter.create_shader_module(code=SOFTMAX_SHADER)
            trainer = SoftmaxTraining(wgpu, adapter, shader, rows, labels, layer, rate=0.03)
            resources.callback(trainer.close)

            def update():
                return trainer.iterate(16)

            device_info = {"backend": "Vulkan", "name": info["device"]}
        else:
            optimizer = torch.optim.AdamW(layer.parameters(), lr=0.02)
            targets = torch.tensor(labels)

            def update():
                optimizer.zero_grad()
                loss = F.cross_entropy(layer(rows), targets)
                loss.backward()
                optimizer.step()
                return float(loss.detach())

            device_info = {"backend": "PyTorch", "name": "CPU"}
        best, best_score = None, (-1, -1)
        for epoch in range(1, epochs + 1):
            loss = update()
            metrics = evaluate_prepared(layer, prepared, center, scale, seed)
            print(json.dumps({"epoch": epoch, "loss": loss, "validation": metrics}), flush=True)
            learned = metrics["learned"]
            score = learned["correct_edges"], learned["exact_scenes"]
            if score > best_score:
                best_score = score
                best = {"schema": CHECKPOINT, "vision": vision.NAME, "epoch": epoch, "seed": seed,
                        "center": center, "scale": scale, "seen": seen, "device": device_info,
                        "weights": {name: value.clone() for name, value in layer.state_dict().items()},
                        "validation": metrics}
    save_checkpoint(output, best)
    return {key: best[key] for key in ("epoch", "device", "validation")}


def load_order_policy(checkpoint):
    state = torch.load(checkpoint, weights_only=True, map_location="cpu")
    if state["schema"] != CHECKPOINT or state["vision"] != vision.NAME:
        raise ValueError("Unsupported scene-order checkpoint")
    layer = nn.Linear(state["center"].numel(), 2)
    layer.load_state_dict(state["weights"])
    return layer.eval(), state


def evaluate(checkpoint, test_paths):
    layer, state = load_order_policy(checkpoint)
    test = read_orders(test_paths)
    require_disjoint(state["seen"], order_identity(test, {}))
    return evaluate_prepared(layer, [pair_features(item.segments) for item in test],
                             state["center"], state["scale"], state["seed"])


def apply(checkpoint, socket, output, project_output, *, anchor_audio=False):
    output, project_output = desktop_output_paths(output, project_output)
    with DesktopClient.session(socket) as client:
        capabilities = client.request({"type": "capabilities"})["result"]
        if "timeline.reorder" not in capabilities["actions"]:
            raise ValueError("This desktop build does not advertise scene reordering")
        for path, request in ((output, "export.video"), (project_output, "project.save")):
            if path is not None and request not in capabilities["requests"]:
                raise ValueError(f"This desktop build does not advertise {request}")
        observation = client.request({"type": "timeline.inspect"})
        timeline = observation["result"]
        rule = "orderable_with_anchored_audio" if anchor_audio else "orderable"
        if not timeline.get(rule) or timeline["ticks_per_second"] != TICKS:
            raise ValueError("Reorder needs a continuous unlocked main track without overlays or bookmarks")
        if "main_track" in timeline:
            clips, = (track["clips"] for track in timeline["tracks"] if track["id"] == timeline["main_track"])
        else:
            clips, = (track["clips"] for track in timeline["tracks"] if track["clips"])
        if len(clips) > MAX_SHOTS:
            raise ValueError(f"Choose a scene with at most {MAX_SHOTS} clips")
        fps = fps_ratio(timeline["fps"]["numerator"], timeline["fps"]["denominator"])
        segments = []
        for clip in clips:
            path = timeline["video_sources"][clip["media"]]
            if not path:
                raise ValueError(f"{clip['id']}: the clip source is unavailable")
            segments.append(order_segment(path, clip["source_in_ticks"], clip["duration_ticks"], fps))
        dimensions = export_dimensions(timeline) if output is not None else None
        layer, state = load_order_policy(checkpoint)
        features, _ = pair_features(segments)
        permutation = best_order(directed_scores(layer, features, state["center"], state["scale"]))
        order = [clips[index]["id"] for index in permutation]
        action = {"type": "timeline.reorder", "clips": order}
        if anchor_audio:
            action["anchor_audio"] = True
        response = client.request({"type": "actions.apply", "expected_revision": observation["revision"],
                                   "actions": [action]},
                                  limit=capabilities.get("max_line_bytes"))
        result = {"revision": response["revision"], "clips": response["result"]["clips"]}
        return publish_desktop(client, result, observation["revision"], project_output, output, dimensions)


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    training = commands.add_parser("train")
    training.add_argument("--train", type=Path, required=True, action="append")
    training.add_argument("--validation", type=Path, required=True, action="append")
    training.add_argument("--output", type=Path, required=True)
    training.add_argument("--epochs", type=int, default=12)
    training.add_argument("--seed", type=int, default=2026)
    training.add_argument("--device", choices=("cpu", "vulkan"), default="cpu")
    testing = commands.add_parser("evaluate")
    testing.add_argument("--checkpoint", type=Path, required=True)
    testing.add_argument("--test", type=Path, required=True, action="append")
    editing = commands.add_parser("apply")
    editing.add_argument("--checkpoint", type=Path, required=True)
    editing.add_argument("--socket", required=True)
    editing.add_argument("--anchor-audio", action="store_true")
    editing.add_argument("--export", type=Path)
    editing.add_argument("--save-project", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "train":
            if args.epochs < 1:
                raise ValueError("--epochs must be positive")
            report = train(args.train, args.validation, args.output, args.epochs, args.seed, args.device)
        elif args.command == "evaluate":
            report = evaluate(args.checkpoint, args.test)
        else:
            report = apply(args.checkpoint, args.socket, args.export, args.save_project, anchor_audio=args.anchor_audio)
        print(json.dumps(report))
    except (OSError, TypeError, ValueError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit order: {error}\n")


if __name__ == "__main__":
    main()
