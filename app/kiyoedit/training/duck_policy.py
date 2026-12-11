"""Learn when to lower background audio from approved Catchim gain envelopes."""

import argparse
from contextlib import ExitStack
from dataclasses import dataclass
import json
from pathlib import Path
import subprocess

import torch
from torch import nn
from torch.nn import functional as F

from cut_policy import (
    DUCK_SCHEMA, MIX_SCHEMA, ORDER_SCHEMA, SCHEMA_ACTIONS, TICKS, DesktopClient, desktop_output_paths,
    export_dimensions, integer, partition_identity, publish_desktop, require_disjoint, save_checkpoint,
)
from mix_policy import (
    GAIN_MAX, GAIN_MIN, SAMPLE_RATE, Mix, decode_audio, features, load_mix_policy, observed_pair, overlap,
    predict, sound,
)

CHECKPOINT = "kiyoedit.duck-policy/1"
HOP = TICKS // 20
FRAME_SAMPLES = SAMPLE_RATE // 20
MAX_ANALYSIS = 120 * TICKS


@dataclass(frozen=True)
class Duck:
    mix: Mix
    points: tuple[tuple[int, float], ...]


def read_ducks(paths):
    latest = {}
    for path in paths:
        with path.open(encoding="utf-8") as stream:
            for line_number, line in enumerate(stream, 1):
                try:
                    row = json.loads(line)
                    if row["schema"] in SCHEMA_ACTIONS or row["schema"] in (MIX_SCHEMA, ORDER_SCHEMA):
                        continue
                    if row["schema"] != DUCK_SCHEMA or row["operation"] != "duck":
                        raise ValueError("Unsupported duck label")
                    project, scene = row["project"], row["scene"]
                    first, second = row["reference"], row["bed"]
                    if any(not isinstance(id_, str) or not id_
                           for id_ in (project, scene, row["event_id"], first["clip"], second["clip"])):
                        raise ValueError("Duck labels require project, scene, event and clip IDs")
                    if first["clip"] == second["clip"]:
                        raise ValueError("Choose different foreground and background clips")
                    reference, bed = sound(first), sound(second)
                    points = tuple((integer(point["time_ticks"]), float(point["gain_db"])) for point in row["points"])
                    if not 2 <= len(points) <= 1024 or points[0][0] < 0 or points[-1][0] > bed.duration or (
                        any(a[0] >= b[0] for a, b in zip(points, points[1:]))
                        or any(not GAIN_MIN <= gain <= GAIN_MAX for _, gain in points)
                    ):
                        raise ValueError("Invalid clip-local gain envelope")
                    if max(gain for _, gain in points) - min(gain for _, gain in points) < 2:
                        raise ValueError("Duck labels need at least 2 dB of gain variation")
                    latest[project, scene, first["clip"], second["clip"]] = Duck(Mix(project, reference, bed), points)
                except (KeyError, TypeError, ValueError) as error:
                    raise ValueError(f"{path}:{line_number}: {error}") from error
    if not latest:
        raise ValueError("No approved duck envelopes found")
    return list(latest.values())


def identity(samples, hashes):
    return partition_identity((item.mix.project for item in samples),
                              (clip.path for item in samples for clip in (item.mix.reference, item.mix.bed)), hashes)


def frames(reference, bed):
    start, duration = overlap(reference, bed)
    if duration > MAX_ANALYSIS:
        raise ValueError("Duck analysis supports overlapping ranges of at most 120 seconds")
    source = reference.source_in + start - reference.start
    samples = decode_audio(reference, source, duration)
    windows = samples[:len(samples)//FRAME_SAMPLES*FRAME_SAMPLES].reshape(-1, FRAME_SAMPLES, 2)
    level = windows.square().mean((1, 2)).clamp_min(1e-12).log10() * 10
    tapered = windows * torch.hann_window(FRAME_SAMPLES)[None, :, None]
    power = torch.fft.rfft(tapered, dim=1).abs().square().sum(2)
    total = power.sum(1).clamp_min(1e-10)
    bands = [(power[:, low:high].sum(1) / total).clamp_min(1e-6).log10()
             for low, high in ((1, 7), (7, 16), (16, 40), (40, 100), (100, 175), (175, 400))]
    flatness = power[:, 7:175].clamp_min(1e-10).log().mean(1) - power[:, 7:175].mean(1).clamp_min(1e-10).log()
    local = torch.stack((level, flatness, *bands), dim=1)
    # Centered context reduces sensitivity to isolated clicks without using clip placement as a feature.
    indices = torch.arange(len(local))[:, None] + torch.arange(-2, 3)
    neighborhood = local[indices.clamp(0, len(local) - 1)]
    rows = torch.cat((local, neighborhood.mean(1), neighborhood.amax(1) - neighborhood.amin(1)), dim=1)
    return rows, start - bed.start


def approved_labels(points, offset, frame_count):
    times = torch.tensor([ticks for ticks, _ in points], dtype=torch.int64)
    values = torch.tensor([gain for _, gain in points])
    centers = offset + HOP // 2 + torch.arange(frame_count) * HOP
    centers = centers.clamp(times[0], times[-1])
    right = torch.searchsorted(times, centers).clamp(1, len(times) - 1)
    left = right - 1
    slope = (centers - times[left]) / (times[right] - times[left])
    gain = values[left] + (values[right] - values[left]) * slope
    return gain <= (values.max() + values.min()) / 2


def prepare(samples):
    rows, labels = [], []
    for sample in samples:
        features, offset = frames(sample.mix.reference, sample.mix.bed)
        rows.append(features)
        labels.append(approved_labels(sample.points, offset, len(features)))
    features, labels = torch.cat(rows), torch.cat(labels)
    if not labels.any() or labels.all():
        raise ValueError("A duck dataset needs both lowered and normal gain frames")
    return features, labels


def metrics(predicted, truth):
    correct = int((predicted & truth).sum())
    positives = int(truth.sum())
    selected = int(predicted.sum())
    return {"frames": len(truth), "duck_frames": positives, "precision": correct / max(1, selected),
            "recall": correct / positives, "f1": 2 * correct / (selected + positives)}


def calibrate(scores, truth):
    cuts = torch.quantile(scores, torch.linspace(0.0, 1.0, 101)).unique()
    candidates = [(metrics(scores >= cutoff, truth), float(cutoff)) for cutoff in cuts]
    return max(candidates, key=lambda x: (x[0]["f1"], x[0]["precision"]))


def logits(layer, data, center, scale):
    with torch.no_grad():
        scores = layer((data - center) / scale)
        return scores[:, 1] - scores[:, 0]


def train(train_paths, validation_paths, output, epochs, seed, device):
    if output.exists() or not output.parent.is_dir():
        raise ValueError("Use a new checkpoint in an existing directory")
    torch.manual_seed(seed)
    training, validation = read_ducks(train_paths), read_ducks(validation_paths)
    hashes = {}
    seen, valid = identity(training, hashes), identity(validation, hashes)
    require_disjoint(seen, valid)
    seen = {key: sorted(set(seen[key]) | set(valid[key])) for key in seen}
    train_rows, labels = prepare(training)
    valid_rows, valid_truth = prepare(validation)
    center, scale = train_rows.mean(0), train_rows.std(0, unbiased=False).clamp_min(0.01)
    normalized = (train_rows - center) / scale
    baseline, baseline_cut = calibrate(valid_rows[:, 0], valid_truth)
    layer = nn.Linear(train_rows.size(1), 2)
    with ExitStack() as resources:
        if device == "vulkan":
            from vulkan_training import SOFTMAX_SHADER, SoftmaxTraining, hardware_device

            wgpu, gpu, info = hardware_device()
            resources.callback(gpu.destroy)
            shader = gpu.create_shader_module(code=SOFTMAX_SHADER)
            trainer = SoftmaxTraining(wgpu, gpu, shader, normalized, labels.to(torch.long).tolist(), layer, rate=0.08)
            resources.callback(trainer.close)

            def update():
                return trainer.iterate(16)

            hardware = info["device"]
        else:
            optimizer = torch.optim.AdamW(layer.parameters(), lr=0.03)
            targets = labels.long()

            def update():
                optimizer.zero_grad()
                loss = F.cross_entropy(layer(normalized), targets)
                loss.backward()
                optimizer.step()
                return float(loss.detach())

            hardware = "CPU"
        best = None
        for epoch in range(1, epochs + 1):
            loss = update()
            validation_report, cutoff = calibrate(logits(layer, valid_rows, center, scale), valid_truth)
            print(json.dumps({"epoch": epoch, "loss": loss, "validation": validation_report}), flush=True)
            if best is None or validation_report["f1"] > best["validation"]["f1"]:
                best = {"schema": CHECKPOINT, "device": hardware, "epoch": epoch, "center": center, "scale": scale,
                        "cutoff": cutoff, "baseline_cutoff": baseline_cut, "seen": seen,
                        "weights": {name: value.clone() for name, value in layer.state_dict().items()},
                        "validation": validation_report}
    save_checkpoint(output, best)
    return {"training_mixes": len(training), "validation_mixes": len(validation), "validation": best["validation"],
            "energy_threshold_validation": baseline, "device": hardware, "epoch": best["epoch"]}


def load_policy(checkpoint):
    state = torch.load(checkpoint, weights_only=True, map_location="cpu")
    if state["schema"] != CHECKPOINT:
        raise ValueError("Unsupported audio-duck checkpoint")
    layer = nn.Linear(state["center"].numel(), 2)
    layer.load_state_dict(state["weights"])
    return layer.eval(), state


def evaluate(checkpoint, paths):
    layer, state = load_policy(checkpoint)
    samples = read_ducks(paths)
    require_disjoint(state["seen"], identity(samples, {}))
    rows, truth = prepare(samples)
    learned = logits(layer, rows, state["center"], state["scale"]) >= state["cutoff"]
    return {"mixes": len(samples), "learned": metrics(learned, truth),
            "energy_threshold": metrics(rows[:, 0] >= state["baseline_cutoff"], truth)}


def envelope(active, offset, duration, normal, lowered):
    # Ignore isolated hops, bridge short pauses, and ramp through the native linear keyframes.
    spans = []
    mask = active.tolist()
    onset = None
    for index, detected in enumerate([*mask, False]):
        if detected and onset is None:
            onset = index
        elif not detected and onset is not None:
            if index - onset >= 2:
                if spans and onset - spans[-1][1] <= 7:
                    spans[-1] = spans[-1][0], index
                else:
                    spans.append((onset, index))
            onset = None
    if not spans or lowered >= normal:
        return []
    result = {0: normal, duration: normal}
    for left, right in spans:
        start, end = offset + left * HOP, min(duration, offset + right * HOP)
        result[max(0, start - 2 * HOP)] = normal
        result[start] = lowered
        result[end] = lowered
        if end < duration:
            result[min(duration, end + 5 * HOP)] = normal
    return [{"time_ticks": ticks, "gain_db": round(gain, 2)} for ticks, gain in sorted(result.items())]


def apply(checkpoint, mix_checkpoint, socket, reference_id, bed_id, output, project_output):
    output, project_output = desktop_output_paths(output, project_output)
    with DesktopClient(socket) as client:
        caps = client.request({"type": "capabilities"})["result"]
        if "audio.set_gain_envelope" not in caps["actions"]:
            raise ValueError("This desktop build does not advertise gain envelopes")
        for path, request in ((output, "export.video"), (project_output, "project.save")):
            if path is not None and request not in caps["requests"]:
                raise ValueError(f"This desktop build does not advertise {request}")
        observation = client.request({"type": "timeline.inspect"})
        timeline = observation["result"]
        reference, bed = observed_pair(timeline, reference_id, bed_id)
        dimensions = export_dimensions(timeline) if output is not None else None
        layer, state = load_policy(checkpoint)
        rows, offset = frames(reference, bed)
        active = logits(layer, rows, state["center"], state["scale"]) >= state["cutoff"]
        points = []
        if active.any():
            lowered = min(bed.gain, float(predict(features(reference, bed), load_mix_policy(mix_checkpoint))))
            points = envelope(active, offset, bed.duration, bed.gain, lowered)
        revision = observation["revision"]
        if points:
            response = client.request({"type": "actions.apply", "expected_revision": revision,
                                       "actions": [{"type": "audio.set_gain_envelope", "clip": bed_id, "points": points}]},
                                      limit=caps.get("max_line_bytes"))
            revision = response["revision"]
        elif client.request({"type": "timeline.inspect"})["revision"] != revision:
            raise ValueError("The desktop timeline changed during inference")
        result = {"revision": revision, "reference": reference_id, "bed": bed_id, "points": points}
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
    editing.add_argument("--mix-checkpoint", type=Path, required=True)
    editing.add_argument("--socket", required=True)
    editing.add_argument("--reference", required=True)
    editing.add_argument("--bed", required=True)
    editing.add_argument("--export", type=Path)
    editing.add_argument("--save-project", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "train":
            if args.epochs < 1:
                raise ValueError("--epochs must be positive")
            result = train(args.train, args.validation, args.output, args.epochs, args.seed, args.device)
        elif args.command == "evaluate":
            result = evaluate(args.checkpoint, args.test)
        else:
            result = apply(args.checkpoint, args.mix_checkpoint, args.socket, args.reference, args.bed,
                           args.export, args.save_project)
        print(json.dumps(result))
    except (KeyError, OSError, TypeError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit duck: {error}\n")


if __name__ == "__main__":
    main()
