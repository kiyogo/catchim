"""Learn static background gain from approved overlapping reference mixes."""

import argparse
from dataclasses import dataclass
from fractions import Fraction
import json
import math
from pathlib import Path
import subprocess

import torch

from cut_policy import (
    DUCK_SCHEMA, FORMATS, MIX_SCHEMA, ORDER_SCHEMA, SCHEMA_ACTIONS, TICKS, DesktopClient, command, desktop_output_paths,
    export_dimensions, input_args, integer, nearest, partition_identity, publish_desktop, require_disjoint,
    save_checkpoint,
)

CHECKPOINT = "kiyoedit.mix-policy/1"
SAMPLE_RATE = 16_000
GAIN_MIN, GAIN_MAX = -60.0, 12.0


@dataclass(frozen=True)
class Sound:
    path: Path
    start: int
    duration: int
    source_in: int
    gain: float


@dataclass(frozen=True)
class Mix:
    project: str
    reference: Sound
    bed: Sound


def sound(item):
    path = Path(item["path"])
    start, duration, source = (integer(item[key]) for key in ("start_ticks", "duration_ticks", "source_in_ticks"))
    gain = item["gain_db"]
    if not path.is_absolute() or min(start, source) < 0 or duration <= 0:
        raise ValueError("Audio needs an absolute source path and a valid range")
    if type(gain) not in (int, float) or not GAIN_MIN <= gain <= GAIN_MAX:
        raise ValueError("Expected a clip gain in [-60, 12] dB")
    return Sound(path, start, duration, source, float(gain))


def overlap(reference, bed):
    start = max(reference.start, bed.start)
    end = min(reference.start + reference.duration, bed.start + bed.duration)
    if end - start < TICKS:
        raise ValueError("Foreground and background must overlap by at least one second")
    return start, end - start


def read_mixes(paths):
    samples = {}
    for path in paths:
        with path.open(encoding="utf-8") as stream:
            for number, line in enumerate(stream, 1):
                try:
                    item = json.loads(line)
                    schema = item["schema"]
                    if schema in SCHEMA_ACTIONS or schema in (ORDER_SCHEMA, DUCK_SCHEMA):
                        continue
                    if schema != MIX_SCHEMA or item["operation"] != "mix":
                        raise ValueError("Unsupported mix label")
                    reference_id, bed_id = item["reference"]["clip"], item["bed"]["clip"]
                    scene = item["scene"]
                    project = item["project"]
                    if any(not isinstance(key, str) or not key for key in
                           (reference_id, bed_id, scene, project, item["event_id"])) or reference_id == bed_id:
                        raise ValueError("A mix needs two different clip IDs and a project, scene and event ID")
                    reference, bed = sound(item["reference"]), sound(item["bed"])
                    overlap(reference, bed)
                    samples[project, scene, reference_id, bed_id] = Mix(project, reference, bed)
                except (TypeError, KeyError, ValueError) as error:
                    raise ValueError(f"{path}:{number}: {error}") from error
    if not samples:
        raise ValueError("No approved audio mixes found")
    return list(samples.values())


def mix_identity(samples, hashes):
    return partition_identity((item.project for item in samples),
                              (clip.path for item in samples for clip in (item.reference, item.bed)), hashes)


def decode_audio(clip, source, length):
    count = nearest(Fraction(length * SAMPLE_RATE, TICKS))
    raw = command(["ffmpeg", "-v", "error", "-xerror", "-nostdin", "-ss", f"{source / TICKS:.8f}",
                   *input_args(clip.path, FORMATS + ",wav,ogg,mp3,flac,aac"),
                   "-map", "0:a:0", "-vn", "-t", f"{length / TICKS:.8f}", "-ac", "2",
                   "-af", f"aresample={SAMPLE_RATE}:async=1:first_pts=0", "-ar", str(SAMPLE_RATE),
                   "-f", "f32le", "pipe:1"])
    samples = torch.frombuffer(bytearray(raw), dtype=torch.float32).reshape(-1, 2) if raw else torch.empty((0, 2))
    # Match the desktop mixer's silent tail if an audio stream ends before the picture.
    if len(samples) < count:
        samples = torch.nn.functional.pad(samples, (0, 0, 0, count - len(samples)))
    if not torch.isfinite(samples).all():
        raise ValueError(f"Non-finite audio samples in {clip.path}")
    return samples[:count]


def audio_windows(clip, start, duration):
    base = clip.source_in + start - clip.start
    if duration <= 18 * TICKS:
        ranges = [(base, duration)]
    else:
        width = 6 * TICKS
        ranges = [(base + offset, width) for offset in (0, (duration - width) // 2, duration - width)]
    for source, length in ranges:
        yield decode_audio(clip, source, length)


def audio_features(clip, start, duration):
    width = SAMPLE_RATE // 20
    windows = list(audio_windows(clip, start, duration))
    peak = max(float(window.abs().amax()) for window in windows)
    power, spectra = [], []
    taper = torch.hann_window(width)
    for window in windows:
        frames = window[:len(window) // width * width].reshape(-1, width, 2)
        power.append(frames.square().mean((1, 2)))
        spectra.append(torch.fft.rfft(frames * taper[None, :, None], dim=1).abs().square().sum(2))
    energies = torch.cat(power)
    spectral = torch.cat(spectra)
    active = energies >= 10.0 ** (-55 / 10)
    if int(active.sum()) < 4:
        raise ValueError(f"Too little audible audio in the overlapping range of {clip.path}")
    level = 10.0 * math.log10(float(torch.quantile(energies[active], 0.75)))
    speech_bins = spectral[active, 15:175].sum()
    band_ratio = float((speech_bins / spectral[active].sum().clamp_min(1e-10)).clamp_min(1e-5).log10() * 10)
    return level, 20.0 * math.log10(peak), band_ratio


def features(reference, bed):
    start, duration = overlap(reference, bed)
    ref_level, ref_peak, ref_band = audio_features(reference, start, duration)
    bed_level, bed_peak, bed_band = audio_features(bed, start, duration)
    relative = ref_level + reference.gain - bed_level
    return torch.tensor([relative, ref_peak + reference.gain, bed_peak - bed_level, ref_band - bed_band],
                        dtype=torch.float64)


def fit(rows, target, penalty):
    bias = target.mean()
    system = rows.T @ rows + penalty * torch.eye(rows.size(1), dtype=rows.dtype)
    weights = torch.linalg.solve(system, rows.T @ (target - bias))
    return weights, bias


def predict(rows, state):
    normalized = (rows - state["center"]) / state["scale"]
    return (normalized @ state["weights"] + state["bias"]).clamp(GAIN_MIN, GAIN_MAX)


def measure(predicted, target):
    error = (predicted - target).abs()
    return {"mixes": len(target), "mean_absolute_error_db": float(error.mean()),
            "within_2_db": int((error <= 2).sum()), "max_error_db": float(error.max())}


def prepare(samples):
    rows = torch.stack([features(item.reference, item.bed) for item in samples])
    return rows, torch.tensor([item.bed.gain for item in samples], dtype=rows.dtype)


def train(train_paths, validation_paths, output):
    if output.exists() or not output.parent.is_dir():
        raise ValueError("Use a new checkpoint path in an existing directory")
    training, validation = read_mixes(train_paths), read_mixes(validation_paths)
    hashes = {}
    seen, valid = mix_identity(training, hashes), mix_identity(validation, hashes)
    require_disjoint(seen, valid)
    seen = {key: sorted(set(seen[key]) | set(valid[key])) for key in seen}
    rows, target = prepare(training)
    valid_rows, valid_target = prepare(validation)
    center, scale = rows.mean(0), rows.std(0, unbiased=False).clamp_min(0.01)
    normalized = (rows - center) / scale
    calibrated_gap = float((target - rows[:, 0]).median())
    candidates = []
    for penalty in (0.01, 0.1, 1.0, 10.0):
        weights, bias = fit(normalized, target, penalty)
        state = {"schema": CHECKPOINT, "center": center, "scale": scale, "weights": weights, "bias": bias,
                 "seen": seen, "penalty": penalty, "calibrated_gap_db": calibrated_gap}
        report = measure(predict(valid_rows, state), valid_target)
        candidates.append((report["mean_absolute_error_db"], state, report))
    _, state, report = min(candidates, key=lambda result: result[0])
    state["validation"] = report
    save_checkpoint(output, state)
    return {"training_mixes": len(training), "validation": report, "penalty": state["penalty"]}


def load_mix_policy(checkpoint):
    state = torch.load(checkpoint, weights_only=True, map_location="cpu")
    if state["schema"] != CHECKPOINT:
        raise ValueError("Unsupported audio-mix checkpoint")
    return state


def evaluate(checkpoint, test_paths):
    state = load_mix_policy(checkpoint)
    test = read_mixes(test_paths)
    require_disjoint(state["seen"], mix_identity(test, {}))
    rows, target = prepare(test)
    fixed_offset = (rows[:, 0] + state["calibrated_gap_db"]).clamp(GAIN_MIN, GAIN_MAX)
    return {"learned": measure(predict(rows, state), target), "calibrated_fixed_gap": measure(fixed_offset, target),
            "calibrated_gap_db": state["calibrated_gap_db"]}


def observed_pair(timeline, reference_id, bed_id):
    if reference_id == bed_id:
        raise ValueError("Choose two distinct audio clips")
    if timeline["ticks_per_second"] != TICKS:
        raise ValueError("Unexpected desktop timebase")
    clips = {clip["id"]: (clip, track["locked"]) for track in timeline["tracks"] for clip in track["clips"]}
    pair = []
    for ident in (reference_id, bed_id):
        clip, locked = clips.get(ident, ({}, False))
        if "static_audio" not in clip or (ident == bed_id and locked):
            raise ValueError(f"{ident}: choose an audible, unprocessed clip and an unlocked background track")
        pair.append(sound({**clip, **clip["static_audio"]}))
    return pair


def apply(checkpoint, socket, reference_id, bed_id, output, project_output):
    output, project_output = desktop_output_paths(output, project_output)
    if reference_id == bed_id:
        raise ValueError("Choose two distinct audio clips")
    with DesktopClient(socket) as client:
        capabilities = client.request({"type": "capabilities"})["result"]
        if "audio.set_gain" not in capabilities["actions"]:
            raise ValueError("This desktop build does not advertise audio.set_gain")
        for path, request in ((output, "export.video"), (project_output, "project.save")):
            if path is not None and request not in capabilities["requests"]:
                raise ValueError(f"This desktop build does not advertise {request}")
        observation = client.request({"type": "timeline.inspect"})
        timeline = observation["result"]
        pair = observed_pair(timeline, reference_id, bed_id)
        dimensions = export_dimensions(timeline) if output is not None else None
        row = features(*pair)
        gain = round(float(predict(row, load_mix_policy(checkpoint))), 2)
        response = client.request({"type": "actions.apply", "expected_revision": observation["revision"],
                                   "actions": [{"type": "audio.set_gain", "clip": bed_id, "gain_db": gain}]},
                                  limit=capabilities.get("max_line_bytes"))
        result = {"revision": response["revision"], "reference": reference_id, "bed": response["result"]["clip"],
                  "gain_db": response["result"]["gain_db"]}
        return publish_desktop(client, result, observation["revision"], project_output, output, dimensions)


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    training = commands.add_parser("train")
    training.add_argument("--train", type=Path, required=True, action="append")
    training.add_argument("--validation", type=Path, required=True, action="append")
    training.add_argument("--output", type=Path, required=True)
    testing = commands.add_parser("evaluate")
    testing.add_argument("--checkpoint", type=Path, required=True)
    testing.add_argument("--test", type=Path, required=True, action="append")
    editing = commands.add_parser("apply")
    editing.add_argument("--checkpoint", type=Path, required=True)
    editing.add_argument("--socket", required=True)
    editing.add_argument("--reference", required=True)
    editing.add_argument("--bed", required=True)
    editing.add_argument("--export", type=Path)
    editing.add_argument("--save-project", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "train":
            result = train(args.train, args.validation, args.output)
        elif args.command == "evaluate":
            result = evaluate(args.checkpoint, args.test)
        else:
            result = apply(args.checkpoint, args.socket, args.reference, args.bed, args.export, args.save_project)
        print(json.dumps(result))
    except (KeyError, OSError, TypeError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit mix: {error}\n")


if __name__ == "__main__":
    main()
