"""Learn where to leave a cut or apply an editable native cross dissolve."""

import argparse
from contextlib import ExitStack
from dataclasses import dataclass
from functools import lru_cache
import json
from math import ceil
from pathlib import Path
import subprocess

import torch
from torch import nn
from torch.nn import functional as F

import vision
from cut_policy import (
    RECORDING_SCHEMAS, TICKS, TRANSITION_SCHEMA, DesktopClient, Segment, decode,
    fps_ratio, integer, partition_identity, require_disjoint, save_checkpoint,
)
from policy_models import fit_ridge

CHECKPOINT = "kiyoedit.transition-policy/1"


@dataclass(frozen=True)
class Transition:
    project: str
    windows: tuple[Segment, Segment]
    duration: int
    maximum: int


def example(project, before, after, duration, maximum, fps):
    start, cut = integer(before["start_ticks"]), integer(after["start_ticks"])
    outgoing_end = start + integer(before["duration_ticks"])
    incoming_length = integer(after["duration_ticks"])
    duration, maximum = integer(duration), integer(maximum)
    if not (0 <= start < cut < outgoing_end <= cut + incoming_length
            and 0 <= duration <= maximum == min(10 * TICKS, outgoing_end - cut)):
        raise ValueError("Invalid transition geometry or duration")
    frames = int(min(maximum, TICKS) * fps / TICKS)
    paths = tuple(Path(clip["path"]) for clip in (before, after))
    offsets = tuple(integer(clip["source_in_ticks"]) for clip in (before, after))
    if frames < 2 or not all(path.is_absolute() for path in paths) or min(offsets) < 0:
        raise ValueError("Cross dissolve needs absolute source paths and two frames of overlap")
    windows = (Segment(paths[0], fps, offsets[0] + cut - start, frames),
               Segment(paths[1], fps, offsets[1], frames))
    return Transition(project, windows, duration, maximum)


def read_transitions(paths):
    latest = {}
    for path in paths:
        with path.open(encoding="utf-8") as stream:
            for number, line in enumerate(stream, 1):
                try:
                    event = json.loads(line)
                    if event["schema"] in RECORDING_SCHEMAS and event["schema"] != TRANSITION_SCHEMA:
                        continue
                    if event["schema"] != TRANSITION_SCHEMA or event["operation"] != "transition":
                        raise ValueError("Unsupported transition label")
                    before, after = event["before"], event["after"]
                    ids = (event["project"], event["scene"], before["clip"], after["clip"])
                    if not all(isinstance(ident, str) and ident for ident in (*ids, event["event_id"])) or ids[2] == ids[3]:
                        raise ValueError("Transition labels need distinct clip IDs and project, scene and event IDs")
                    fps = fps_ratio(event["fps"]["numerator"], event["fps"]["denominator"])
                    latest[ids] = example(ids[0], before, after, event["duration_ticks"],
                                          event["max_duration_ticks"], fps)
                except (KeyError, TypeError, ValueError) as error:
                    raise ValueError(f"{path}:{number}: {error}") from error
    if not latest:
        raise ValueError("No approved transitions found")
    return list(latest.values())


def identity(samples, cache):
    return partition_identity((item.project for item in samples),
                              (window.path for item in samples for window in item.windows), cache)


def describe(window):
    rgb, audio, context = decode(window, semantic=True, include_appearance=True)
    rgb = rgb.float() / 255
    return (rgb.mean((0, 2, 3)), (rgb[1:] - rgb[:-1]).abs().mean(), audio.mean(0),
            F.normalize(context[:, vision.CHANNELS:].mean(0), dim=0))


def features(item, describe_window):
    (color_a, motion_a, audio_a, vision_a), (color_b, motion_b, audio_b, vision_b) = map(describe_window, item.windows)
    return torch.cat(((color_b - color_a).abs(), torch.stack((
        motion_a, motion_b, (audio_b - audio_a).abs().mean(),
        audio_a.mean(), audio_b.mean(), (vision_a @ vision_b),
    ))))


def prepare(samples):
    describe_window = lru_cache(maxsize=256)(describe)
    return torch.stack([features(item, describe_window) for item in samples])


@torch.no_grad()
def estimate(layer, state, rows, samples):
    rows = (rows - state["center"]) / state["scale"]
    logits = layer(rows)
    margins = logits[:, 1] - logits[:, 0]
    seconds = (rows - state["duration_center"]) @ state["duration_weights"] + state["duration_bias"]
    if not torch.isfinite(margins).all() or not torch.isfinite(seconds).all():
        raise ValueError("Transition policy generated a non-finite estimate")
    limits = torch.tensor([item.maximum for item in samples])
    minimums = torch.tensor([ceil(2 * TICKS / item.windows[0].fps) for item in samples])
    durations = (seconds * TICKS).round().maximum(minimums).minimum(limits).to(torch.long)
    return margins, durations


def predict(layer, state, rows, samples):
    margins, durations = estimate(layer, state, rows, samples)
    return torch.where(margins > state.get("dissolve_margin", 0.), durations, 0)


def validation_margin(margins, samples, max_false_dissolves):
    cuts = torch.tensor([item.duration == 0 for item in samples])
    false_margins = margins[cuts & (margins > 0)]
    suppress = false_margins.numel() - max_false_dissolves
    # Scores equal to the threshold also stay cuts, including tied scores.
    return float(false_margins.kthvalue(suppress).values) if suppress > 0 else 0.


def metrics(predicted, samples):
    labels = torch.tensor([item.duration for item in samples])
    cut = labels == 0
    if not cut.any() or cut.all():
        raise ValueError("Each evaluation partition needs both hard cuts and dissolves")
    correct = (predicted > 0) == ~cut
    return {"pairs": len(samples), "correct_actions": int(correct.sum()),
            "balanced_accuracy": float((correct[cut].float().mean() + correct[~cut].float().mean()) / 2),
            "false_dissolves": int((predicted[cut] > 0).sum()),
            "mean_duration_error_ms": float((predicted - labels).abs().float().mean()) * 1000 / TICKS}


def train(train_paths, valid_paths, output, device, epochs, seed, max_false_dissolves=None):
    if output.exists() or not output.parent.is_dir() or epochs < 1:
        raise ValueError("Use a new checkpoint path and at least one training epoch")
    if max_false_dissolves is not None and max_false_dissolves < 0:
        raise ValueError("--max-validation-false-dissolves must be nonnegative")
    training, validation = read_transitions(train_paths), read_transitions(valid_paths)
    hashes = {}
    trained, validated = identity(training, hashes), identity(validation, hashes)
    require_disjoint(trained, validated)
    labels = torch.tensor([item.duration for item in training])
    positive = labels > 0
    if int(positive.sum()) < 2 or int((~positive).sum()) < 2:
        raise ValueError("Training needs at least two approved examples of each action")
    rows = prepare(training)
    valid_rows = prepare(validation)
    center, scale = rows.mean(0), rows.std(0, unbiased=False).clamp_min(0.005)
    rows = (rows - center) / scale
    duration_center = rows[positive].mean(0)
    weights, bias = fit_ridge(rows[positive] - duration_center, labels[positive].float() / TICKS, penalty=4.)
    state = {"schema": CHECKPOINT, "vision": vision.NAME, "center": center, "scale": scale,
             "duration_center": duration_center, "duration_weights": weights, "duration_bias": bias,
             "default_duration": int(labels[positive].median()),
             "seen": {key: sorted(set(trained[key]) | set(validated[key])) for key in trained}}
    torch.manual_seed(seed)
    layer = nn.Linear(rows.shape[1], 2)
    targets = positive.long()
    with ExitStack() as resources:
        if device == "vulkan":
            from vulkan_training import SOFTMAX_SHADER, SoftmaxTraining, hardware_device
            wgpu, gpu, info = hardware_device()
            resources.callback(gpu.destroy)
            shader = gpu.create_shader_module(code=SOFTMAX_SHADER)
            trainer = SoftmaxTraining(wgpu, gpu, shader, rows, targets.tolist(), layer, rate=0.03)
            resources.callback(trainer.close)
            hardware = info["device"]

            def step():
                return trainer.iterate(8)
        else:
            optimizer = torch.optim.AdamW(layer.parameters(), lr=0.03)
            hardware = "CPU"

            def step():
                optimizer.zero_grad()
                loss = F.cross_entropy(layer(rows), targets)
                loss.backward()
                optimizer.step()
                return float(loss.detach())

        best = None
        for epoch in range(1, epochs + 1):
            loss = step()
            margins, durations = estimate(layer, state, valid_rows, validation)
            calibrated = {}
            if max_false_dissolves is not None:
                calibrated["dissolve_margin"] = validation_margin(margins, validation, max_false_dissolves)
                calibrated["max_validation_false_dissolves"] = max_false_dissolves
            prediction = torch.where(margins > calibrated.get("dissolve_margin", 0.), durations, 0)
            report = metrics(prediction, validation)
            print(json.dumps({"epoch": epoch, "loss": loss, "validation": report, **calibrated}), flush=True)
            candidate = (report["balanced_accuracy"], -report["mean_duration_error_ms"])
            if max_false_dissolves is not None:
                candidate = (candidate[0], -report["false_dissolves"], candidate[1])
            if best is None or candidate > score:
                score = candidate
                best = {**state, **calibrated, "weights": {key: value.clone() for key, value in layer.state_dict().items()},
                        "epoch": epoch, "device": hardware, "validation": report}
    save_checkpoint(output, best)
    return {"training_pairs": len(training), "validation": best["validation"], "device": hardware,
            "epoch": best["epoch"], **{key: best[key] for key in calibrated}}


def load_policy(path):
    state = torch.load(path, weights_only=True, map_location="cpu")
    if state["schema"] != CHECKPOINT or state["vision"] != vision.NAME:
        raise ValueError("Unsupported transition checkpoint")
    layer = nn.Linear(state["center"].numel(), 2)
    layer.load_state_dict(state["weights"])
    return layer.eval(), state


def evaluate(checkpoint, paths):
    layer, state = load_policy(checkpoint)
    samples = read_transitions(paths)
    require_disjoint(state["seen"], identity(samples, {}))
    predictions = predict(layer, state, prepare(samples), samples)
    return {"learned": metrics(predictions, samples),
            "always_cut": metrics(torch.zeros(len(samples), dtype=torch.long), samples),
            "always_dissolve": metrics(torch.tensor([min(item.maximum, state["default_duration"]) for item in samples]),
                                       samples),
            "pairs": [{"project": item.project, "duration_ticks": item.duration, "predicted_ticks": int(guess)}
                      for item, guess in zip(samples, predictions, strict=True)]}


def apply(checkpoint, client, pairs):
    caps = client.request({"type": "capabilities"})["result"]
    if "transition.inspect" not in caps["requests"] or "transition.set" not in caps["actions"]:
        raise ValueError("This desktop build does not advertise cross dissolves")
    if not pairs or len(pairs) > caps["max_batch"]:
        raise ValueError("Choose transitions within the desktop batch limit")
    observed = client.request({"type": "timeline.inspect"})
    timeline = observed["result"]
    if timeline["ticks_per_second"] != TICKS:
        raise ValueError("Unexpected desktop timebase")
    fps = fps_ratio(timeline["fps"]["numerator"], timeline["fps"]["denominator"])
    clips = {clip["id"]: clip for track in timeline["tracks"] for clip in track["clips"]}

    def source(ident):
        clip = clips[ident]
        path = timeline["video_sources"].get(clip["media"])
        if not path:
            raise ValueError(f"{ident}: source video is unavailable")
        return {**clip, "path": path}

    samples = []
    for before, after in pairs:
        reply = client.request({"type": "transition.inspect", "before": before, "clip": after})
        if reply["revision"] != observed["revision"]:
            raise ValueError("The timeline changed while inspecting the transition pairs")
        duration = reply["result"]
        samples.append(example(timeline["project"], source(before), source(after), duration["duration_ticks"],
                               duration["max_duration_ticks"], fps))
    layer, state = load_policy(checkpoint)
    durations = predict(layer, state, prepare(samples), samples).tolist()
    actions = [{"type": "transition.set", "before": before, "clip": after, "duration_ticks": ticks}
               for (before, after), ticks in zip(pairs, durations, strict=True)]
    result = client.request({"type": "actions.apply", "expected_revision": observed["revision"], "actions": actions},
                            limit=caps.get("max_line_bytes"))
    return {"revision": result["revision"], **result["result"]}


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    training = sub.add_parser("train")
    training.add_argument("--train", type=Path, action="append", required=True)
    training.add_argument("--validation", type=Path, action="append", required=True)
    training.add_argument("--output", type=Path, required=True)
    training.add_argument("--device", choices=("cpu", "vulkan"), default="cpu")
    training.add_argument("--epochs", type=int, default=16)
    training.add_argument("--seed", type=int, default=2026)
    training.add_argument("--max-validation-false-dissolves", type=int, metavar="COUNT",
                          help="Fit a conservative dissolve threshold with at most COUNT false dissolves on validation")
    testing = sub.add_parser("evaluate")
    testing.add_argument("--checkpoint", type=Path, required=True)
    testing.add_argument("--test", type=Path, action="append", required=True)
    args = parser.parse_args()
    try:
        result = (train(args.train, args.validation, args.output, args.device, args.epochs, args.seed,
                        max_false_dissolves=args.max_validation_false_dissolves)
                  if args.command == "train" else evaluate(args.checkpoint, args.test))
        print(json.dumps(result))
    except (KeyError, ValueError, OSError, TypeError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit transition: {error}\n")


if __name__ == "__main__":
    main()
