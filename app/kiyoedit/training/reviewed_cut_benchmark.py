"""Evaluate a checkpoint against visually reviewed cuts in released films."""

import argparse
from dataclasses import asdict, dataclass
from fractions import Fraction
import hashlib
import json
from pathlib import Path
import subprocess

import torch

from cut_policy import (
    JOINT_TASKS, TICKS, Segment, boundary_scores, command, decode, fps_ratio, frame_limit, integer, load_model, nearest,
    require_disjoint, rgb_boundary_scores, score_windows,
)
from policy_models import DECISIONS, Decision, choose, decision_metrics

SCHEMA = "kiyoedit.reviewed-cuts/1"
METHODS = ("learned_split_rank", "adjacent_rgb", "midpoint")


@dataclass(frozen=True)
class ReviewedWindow:
    start: int
    frames: int
    reference: Decision


@dataclass(frozen=True)
class ReviewedFilm:
    ident: str
    path: Path
    fps: Fraction
    info: dict
    windows: tuple[ReviewedWindow, ...]


def review_windows(entries, film_frames, fps):
    windows = []
    previous_end = 0
    for entry in entries:
        start = integer(entry["start_frame"])
        frames = integer(entry["frames"])
        if start < previous_end or not 2 <= frames <= frame_limit(fps) or start + frames > film_frames:
            raise ValueError("Reviewed windows must be ordered, disjoint and inside the film")
        cut = entry["cut_frame"]
        if cut is not None and not start < integer(cut) < start + frames:
            raise ValueError("A reviewed cut must be an interior absolute frame")
        reference = Decision("keep", None) if cut is None else Decision("split", cut - start)
        windows.append(ReviewedWindow(start, frames, reference))
        previous_end = start + frames
    if {window.reference.task for window in windows} != {"keep", "split"}:
        raise ValueError("Each film needs both single-cut and continuous-shot windows")
    return tuple(windows)


def read_manifest(manifest, directory):
    document = json.loads(manifest.read_text(encoding="utf-8"))
    if document["schema"] != SCHEMA or not document["films"]:
        raise ValueError("Expected a reviewed-cut manifest with at least one film")
    films = []
    ids, hashes = set(), set()
    for entry in document["films"]:
        ident = entry["id"]
        filename = Path(entry["file"])
        if not isinstance(ident, str) or not ident or filename.name != str(filename) or ident in ids:
            raise ValueError("Invalid or repeated film ID or filename")
        if any(not isinstance(entry[key], str) or not entry[key].strip()
               for key in ("title", "credit", "source_page", "source_url", "license_url")):
            raise ValueError(f"{ident}: film credits and source license are required")
        path = directory / filename
        if not path.is_file():
            raise ValueError(f"Missing benchmark media: {path}")
        with path.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        if digest != entry["sha256"] or digest in hashes:
            raise ValueError(f"{ident}: benchmark media differs from the reviewed copy or appears twice")
        ids.add(ident)
        hashes.add(digest)
        fps = fps_ratio(entry["fps"]["numerator"], entry["fps"]["denominator"])
        frame_count = integer(entry["frame_count"])
        info = json.loads(command(["ffprobe", "-v", "error", "-select_streams", "V:0", "-show_entries",
                                   "stream=avg_frame_rate,nb_frames", "-of", "json", str(path)]))["streams"]
        if len(info) != 1 or Fraction(info[0]["avg_frame_rate"]) != fps or int(info[0]["nb_frames"]) != frame_count:
            raise ValueError(f"{ident}: frame rate or frame count differs from the manifest")
        films.append(ReviewedFilm(ident, path, fps, entry, review_windows(entry["windows"], frame_count, fps)))
    return films


def check_disjoint(state, films):
    require_disjoint(state["seen"], {
        "projects": [hashlib.sha256(film.ident.encode()).hexdigest() for film in films],
        "sources": [film.info["sha256"] for film in films],
    })


@torch.inference_mode()
def evaluate_window(model, task, film, window):
    segment = Segment(film.path, film.fps, nearest(window.start * TICKS / film.fps), window.frames)
    features = decode(segment, model.semantic, getattr(model, "appearance", False))
    if task in JOINT_TASKS:
        actions, best_frames = score_windows(model, ((features, 1, slice(None)),))
        decision = choose(actions, best_frames, decisions=model.decisions)
        forced_split = int(best_frames[0])
        pixels = rgb_boundary_scores(features[0])
    else:
        scores, pixels = boundary_scores(model, features)
        forced_split = int(scores.argmax()) + 1
        decision = Decision("split", forced_split)
    return {
        "film": film.ident, "start_frame": window.start, "frames": window.frames,
        "reference": asdict(window.reference), "prediction": asdict(decision),
        "learned_split_rank": forced_split, "adjacent_rgb": int(pixels.argmax()) + 1, "midpoint": window.frames // 2,
    }


def summarize(results, decisions=DECISIONS):
    pairs = [(Decision(**row["reference"]), Decision(**row["prediction"])) for row in results]
    metrics = decision_metrics(pairs, decisions)
    split_windows = [row for row in results if row["reference"]["task"] == "split"]
    split_predictions = sum(row["prediction"]["task"] == "split" for row in results)
    localized = sum(pred.task == "split" and gold.cut is not None and abs(pred.cut - gold.cut) <= 2
                    for gold, pred in pairs)
    forced = {}
    for method in METHODS:
        errors = [abs(row[method] - row["reference"]["cut"]) for row in split_windows]
        forced[method] = {"mean_error_frames": sum(errors) / len(errors),
                          "within_two_frames": sum(error <= 2 for error in errors) / len(errors)}
    return {
        **metrics,
        "reviewed_cuts": len(split_windows),
        "localized_splits": localized,
        "split_precision_within_two_frames": localized / split_predictions if split_predictions else None,
        "split_recall_within_two_frames": localized / len(split_windows),
        "forced_localization_on_cut_windows": forced,
    }


def evaluate(checkpoint, manifest, media_directory):
    films = read_manifest(manifest, media_directory.resolve(strict=True))
    model, state = load_model(checkpoint)
    task = state.get("task", "split")
    if task not in (*JOINT_TASKS, "split"):
        raise ValueError("The reviewed-cut benchmark expects an Assembly, Auto or Split checkpoint")
    decisions = model.decisions if task in JOINT_TASKS else DECISIONS
    check_disjoint(state, films)
    by_film = {film.ident: [evaluate_window(model, task, film, window) for window in film.windows] for film in films}
    results = [item for items in by_film.values() for item in items]
    return {
        "scope": "reviewed single cuts and continuous shots in released films",
        "checkpoint": str(checkpoint.resolve()),
        "checkpoint_schema": state["schema"],
        "vision": state.get("vision", "rgb"),
        "task": task,
        "overall": summarize(results, decisions),
        "films": {
            film.ident: {"title": film.info["title"], "credit": film.info["credit"],
                         "source_page": film.info["source_page"], "source_url": film.info["source_url"],
                         "license_url": film.info["license_url"], **summarize(by_film[film.ident], decisions)}
            for film in films
        },
        "windows": results,
    }


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--checkpoint", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--media-dir", type=Path, required=True)
    args = parser.parse_args()
    try:
        print(json.dumps(evaluate(args.checkpoint, args.manifest, args.media_dir), indent=2, ensure_ascii=False))
    except (OSError, TypeError, KeyError, ValueError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit reviewed cuts: {error}\n")


if __name__ == "__main__":
    main()
