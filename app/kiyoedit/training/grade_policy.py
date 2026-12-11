"""Learn native clip color correction from approved reference and target pairs."""

import argparse
from dataclasses import dataclass
import json
from pathlib import Path
import subprocess

import torch

from cut_policy import (
    GRADE_SCHEMA, RECORDING_SCHEMAS, TICKS, DesktopClient, command, desktop_output_paths, export_dimensions,
    input_args, integer, partition_identity, publish_desktop, require_disjoint, save_checkpoint,
)
from policy_models import fit_ridge

CHECKPOINT = "kiyoedit.grade-policy/1"
CONTROLS = ("exposure", "saturation", "temperature")
LIMITS = torch.tensor([[-4., -1., -1.], [4., 2., 1.]], dtype=torch.float64)
LUMA = torch.tensor([.2126, .7152, .0722], dtype=torch.float64)
WIDTH, HEIGHT = 80, 48


@dataclass(frozen=True)
class Shot:
    path: Path
    source_in: int
    duration: int


@dataclass(frozen=True)
class GradePair:
    project: str
    reference: Shot
    target: Shot
    grade: tuple[float, ...]


def shot(item):
    path = Path(item["path"])
    start = integer(item["source_in_ticks"])
    duration = integer(item["duration_ticks"])
    if not path.is_absolute() or start < 0 or duration < TICKS:
        raise ValueError("Color matching needs an absolute video path and at least one second")
    return Shot(path, start, duration)


def read_grades(paths):
    latest = {}
    for path in paths:
        with path.open(encoding="utf-8") as stream:
            for number, line in enumerate(stream, 1):
                try:
                    row = json.loads(line)
                    schema = row["schema"]
                    if schema in RECORDING_SCHEMAS and schema != GRADE_SCHEMA:
                        continue
                    if schema != GRADE_SCHEMA or row["operation"] != "grade":
                        raise ValueError("Unsupported grade label")
                    project, scene = row["project"], row["scene"]
                    reference, target = row["reference"], row["target"]
                    first, second = reference["clip"], target["clip"]
                    if any(not isinstance(key, str) or not key for key in (project, scene, first, second, row["event_id"])):
                        raise ValueError("Grade needs project, scene, clip and event IDs")
                    if first == second or reference["grade"] != {} or set(target["grade"]) != set(CONTROLS):
                        raise ValueError("Grade needs a clean reference and a different approved target")
                    values = tuple(target["grade"][control] for control in CONTROLS)
                    for value, low, high in zip(values, LIMITS[0].tolist(), LIMITS[1].tolist(), strict=True):
                        if type(value) not in (int, float) or not low <= value <= high:
                            raise ValueError("Invalid native color parameter")
                    latest[project, scene, first, second] = GradePair(project, shot(reference), shot(target), values)
                except (KeyError, TypeError, ValueError) as error:
                    raise ValueError(f"{path}:{number}: {error}") from error
    if not latest:
        raise ValueError("No approved reference grades found")
    return list(latest.values())


def identity(samples, cache):
    return partition_identity((item.project for item in samples),
                              (clip.path for item in samples for clip in (item.reference, item.target)), cache)


def read_pixels(clip):
    window = TICKS
    offsets = (0, (clip.duration - window) // 2, clip.duration - window)
    if clip.duration <= 3 * TICKS:
        offsets = (0,)
        window = clip.duration
    frames = []
    for offset in offsets:
        raw = command(["ffmpeg", "-v", "error", "-xerror", "-nostdin", "-filter_threads", "1", "-ss",
                       f"{(clip.source_in + offset) / TICKS:.8f}", *input_args(clip.path), "-map", "0:V:0", "-an",
                       "-t", f"{window / TICKS:.8f}", "-vf", f"fps=2:start_time=0,scale={WIDTH}:{HEIGHT}:flags=area",
                       "-c:v", "rawvideo", "-threads:v", "1", "-pix_fmt", "rgb24", "-f", "rawvideo", "pipe:1"])
        if not raw:
            raise ValueError(f"No frames available in the requested range of {clip.path}")
        pixels = torch.frombuffer(bytearray(raw), dtype=torch.uint8).reshape(-1, HEIGHT, WIDTH, 3)
        frames.append(pixels.to(torch.float64) / 255.0)
    return torch.cat(frames)


def describe(rgb):
    pixels = rgb.reshape(-1, 3)
    luma = pixels @ LUMA
    center = pixels.mean(0)
    quantiles = torch.quantile(luma, torch.tensor([.10, .50, .90], dtype=luma.dtype))
    chroma = (pixels - luma[:, None]).abs().mean()
    exposure = (luma.mean() + .01).log2()
    return torch.cat((exposure.reshape(1), (quantiles + .01).log2(), (center + .01).log2(),
                      (chroma + .005).log2().reshape(1)))


def features(reference, target):
    source = describe(target)
    return torch.cat((describe(reference) - source, source))


def native_grade(pixels, controls):
    exposure, saturation, temperature = controls
    adjusted = (pixels * (2 ** exposure)) * torch.stack((1 + .1 * temperature, temperature.new_tensor(1),
                                                          1 - .1 * temperature))
    luma = (adjusted @ LUMA).unsqueeze(-1)
    return (luma + (adjusted - luma) * (1 + saturation)).clamp(0, 1)


def predict(rows, state):
    adjusted = (rows - state["center"]) / state["scale"]
    return (adjusted @ state["weights"] + state["bias"]).clamp(LIMITS[0], LIMITS[1])


def parameter_mae(predicted, truth):
    return {control: float(mae) for control, mae in zip(CONTROLS, (predicted - truth).abs().mean(0), strict=True)}


def pixel_pairs(samples):
    for item in samples:
        yield read_pixels(item.reference), read_pixels(item.target)


def labels_for(samples):
    return torch.tensor([item.grade for item in samples], dtype=torch.float64)


def prepare(samples):
    return torch.stack([features(reference, target) for reference, target in pixel_pairs(samples)]), labels_for(samples)


def train(train_paths, validation_paths, output):
    if output.exists() or not output.parent.is_dir():
        raise ValueError("Use a new checkpoint path in an existing directory")
    training, validation = read_grades(train_paths), read_grades(validation_paths)
    cache = {}
    trained, valid = identity(training, cache), identity(validation, cache)
    require_disjoint(trained, valid)
    seen = {key: sorted(set(trained[key]) | set(valid[key])) for key in trained}
    rows, labels = prepare(training)
    valid_rows, valid_labels = prepare(validation)
    center, scale = rows.mean(0), rows.std(0, unbiased=False).clamp_min(.005)
    normalized = (rows - center) / scale
    errors = []
    for penalty in (.01, .1, 1., 10.):
        weights, bias = fit_ridge(normalized, labels, penalty)
        state = {"schema": CHECKPOINT, "weights": weights, "bias": bias, "center": center, "scale": scale,
                 "seen": seen, "penalty": penalty}
        error = parameter_mae(predict(valid_rows, state), valid_labels)
        errors.append((sum(error.values()), state, error))
    _, state, validation = min(errors, key=lambda candidate: candidate[0])
    save_checkpoint(output, state)
    return {"training": len(training), "held_out_validation": len(valid_labels), "validation_parameter_mae": validation,
            "regularization": state["penalty"]}


def load_policy(path):
    state = torch.load(path, weights_only=True, map_location="cpu")
    if state["schema"] != CHECKPOINT:
        raise ValueError("Unsupported color grade checkpoint")
    return state


def evaluate(checkpoint, test_paths, paired_pixels=False):
    state = load_policy(checkpoint)
    samples = read_grades(test_paths)
    require_disjoint(state["seen"], identity(samples, {}))
    predicted, errors = [], []
    for reference, target in pixel_pairs(samples):
        row = features(reference, target)
        grade = predict(row, state)
        predicted.append(grade)
        if paired_pixels:
            if reference.shape != target.shape:
                raise ValueError("Pixel evaluation requires aligned clips with matching sampled frame counts")
            exposure_only = torch.stack((row[0].clamp(-4, 4), row.new_zeros(()), row.new_zeros(())))
            errors.append([(reference - value).abs().mean().item() * 255
                           for value in (target, native_grade(target, exposure_only), native_grade(target, grade))])
    result = {"clips": len(samples), "parameter_mae": parameter_mae(torch.stack(predicted), labels_for(samples))}
    if errors:
        result["sampled_pixel_mae_rgb8"] = dict(zip(
            ("uncorrected", "exposure_only", "learned"), torch.tensor(errors).mean(0).tolist(), strict=True))
        result["sampled_pixel_pairs"] = len(errors)
    return result


def observed_shot(timeline, clips, ident, *, reference=False):
    item, locked = clips.get(ident, ({}, False))
    if "color_grade" not in item or (not reference and locked):
        raise ValueError(f"{ident}: choose compatible visible video and unlock the target track")
    if reference and item["color_grade"]:
        raise ValueError("The reference clip must have its look baked into the source media")
    path = timeline["video_sources"].get(item["media"])
    if not path:
        raise ValueError(f"{ident}: source video is unavailable")
    return shot({**item, "path": path})


def apply_grades(checkpoint, socket, reference, targets, output=None, project_output=None):
    output, project_output = desktop_output_paths(output, project_output)
    with DesktopClient.session(socket) as client:
        caps = client.request({"type": "capabilities"})["result"]
        if "color.grade" not in caps["actions"]:
            raise ValueError("This desktop build does not advertise color.grade")
        for path, request in ((output, "export.video"), (project_output, "project.save")):
            if path is not None and request not in caps["requests"]:
                raise ValueError(f"This desktop build does not advertise {request}")
        observation = client.request({"type": "timeline.inspect"})
        timeline = observation["result"]
        if timeline["ticks_per_second"] != TICKS:
            raise ValueError("Unexpected desktop timebase")
        clips = {item["id"]: (item, track["locked"]) for track in timeline["tracks"] for item in track["clips"]}
        if targets is None:
            main, = (track for track in timeline["tracks"] if track["id"] == timeline["main_track"])
            targets = [item["id"] for item in main["clips"]]
        if not targets or len(targets) > caps["max_batch"] or len(targets) != len(set(targets)):
            raise ValueError("Choose distinct grade targets within the desktop transaction limit")
        if isinstance(reference, str):
            if reference in targets:
                raise ValueError("Choose different reference and target clips")
            source = observed_shot(timeline, clips, reference, reference=True)
        else:
            source = reference
        target_shots = [observed_shot(timeline, clips, ident) for ident in targets]
        dimensions = export_dimensions(timeline) if output is not None else None
        reference_pixels = read_pixels(source)
        state = load_policy(checkpoint)
        actions = []
        for ident, target in zip(targets, target_shots, strict=True):
            prediction = predict(features(reference_pixels, read_pixels(target)), state)
            params = dict(zip(CONTROLS, (round(value, 5) for value in prediction.tolist()), strict=True))
            actions.append({"type": "color.grade", "clip": ident, "params": params})
        response = client.request({"type": "actions.apply", "expected_revision": observation["revision"],
                                   "actions": actions}, limit=caps.get("max_line_bytes"))
        grades = response["result"]["actions"] if len(actions) > 1 else [response["result"]]
        result = {"revision": response["revision"], "reference": str(source.path) if isinstance(reference, Shot) else reference,
                  "grades": grades}
        return publish_desktop(client, result, observation["revision"], project_output, output, dimensions)


def apply(checkpoint, socket, reference_id, target_id, output, project_output):
    result = apply_grades(checkpoint, socket, reference_id, [target_id], output, project_output)
    grade, = result.pop("grades")
    return {**result, **grade}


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
    testing.add_argument("--paired-pixels", action="store_true", help="Compare RGB on aligned reference and target pairs")
    editing = commands.add_parser("apply")
    editing.add_argument("--checkpoint", type=Path, required=True)
    editing.add_argument("--socket", required=True)
    editing.add_argument("--reference", required=True)
    editing.add_argument("--target", required=True)
    editing.add_argument("--export", type=Path)
    editing.add_argument("--save-project", type=Path)
    args = parser.parse_args()
    try:
        if args.command == "train":
            result = train(args.train, args.validation, args.output)
        elif args.command == "evaluate":
            result = evaluate(args.checkpoint, args.test, args.paired_pixels)
        else:
            result = apply(args.checkpoint, args.socket, args.reference, args.target, args.export, args.save_project)
        print(json.dumps(result))
    except (ValueError, KeyError, TypeError, OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit grade: {error}\n")


if __name__ == "__main__":
    main()
