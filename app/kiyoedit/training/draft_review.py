"""Render two Catchim drafts, collect a preference, and export the chosen timeline."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import secrets
import subprocess
import tempfile

import torch

from cut_policy import DesktopClient
from edit_project import desktop, observe, publish_output, read_brief, render_project, verify_stage

REVIEW = "kiyoedit.draft-review/1"
PREFERENCE = "kiyoedit.draft-preference/1"
CHOICES = ("A", "B")
DRAFT_FILES = ("edited.catchim", "edited.mp4", "report.json")


def read_json(path):
    return json.loads(path.read_text(encoding="utf-8"))


def write_json(path, data):
    path.write_text(json.dumps(data, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def media_references(project_path):
    project = read_json(project_path)
    return {asset["id"]: (project_path.parent / asset["path"]).resolve()
            for asset in project["mediaAssets"] if asset["path"]}


def active_media(draft, report):
    state = report["after"]
    ids = {clip["media"] for track in state["tracks"] for clip in track["clips"] if clip["media"]}
    assets = media_references(draft / "edited.catchim")
    if ids - assets.keys():
        raise ValueError("The draft contains unresolved media references")
    return {assets[ident] for ident in ids}

def licensed_sources(manifest, media):
    if manifest is None:
        return []
    data = read_json(manifest)
    if data["schema"] != "kiyoedit.draft-rights/1":
        raise ValueError("Unexpected rights manifest schema")
    entries = {}
    for entry in data["sources"]:
        path = (manifest.parent / entry["path"]).resolve(strict=True)
        if path in entries or not all(isinstance(entry[key], str) and entry[key].strip()
                                      for key in ("origin", "license")):
            raise ValueError("Rights entries need unique files, a source identifier and a license")
        entries[path] = {"path": str(path), "origin": entry["origin"].strip(), "license": entry["license"].strip()}
    missing = media - entries.keys()
    if missing:
        raise ValueError(f"Missing rights for {min(missing)}")
    return [entries[path] for path in sorted(media)]


def prepare_review(executable, source, alternative, brief, output_parent, criterion, size, rights=None):
    if not criterion.strip():
        raise ValueError("Describe the criterion before preparing the review")
    if (alternative is None) == (brief is None):
        raise ValueError("Choose either a saved alternative or an editing brief")
    sources = ((source, {}), (alternative or source, brief or {}))
    inputs = {path: digest(path) for path, _ in sources}
    media_paths = {asset for path in inputs for asset in media_references(path).values()}
    initial_media = {path: digest(path) for path in media_paths if path.is_file()}
    with tempfile.TemporaryDirectory(dir=output_parent, prefix=".kiyoedit-review-") as folder:
        staging = Path(folder)
        swap = secrets.randbelow(2)
        drafts, media, states = {}, set(), []
        for label, (path, steps) in zip(CHOICES, sources[swap:] + sources[:swap], strict=True):
            draft = staging / label
            draft.mkdir()
            report = render_project(executable, path, steps, draft, size)
            states.append(report["after"])
            media.update(active_media(draft, report))
            drafts[label] = {name: digest(draft / name) for name in DRAFT_FILES}
        project, scene = states[0]["project"], states[0]["scene"]
        if any((state["project"], state["scene"]) != (project, scene) for state in states):
            raise ValueError("Compare drafts of the same project and active scene")
        if any(digest(path) != original for path, original in inputs.items()):
            raise ValueError("A source project changed while generating the review")
        sources = licensed_sources(rights, media)
        assets = {str(path): digest(path) for path in sorted(media)}
        if any(initial_media.get(path) != assets[str(path)] for path in media):
            raise ValueError("Source media changed while generating the review")
        write_json(staging / "review.json", {"schema": REVIEW, "criterion": criterion.strip(),
                   "project": project, "scene": scene, "drafts": drafts, "assets": assets, "rights": sources})
        return publish_output(staging, output_parent, prefix="kiyoedit-review-")


def prepare_transition_review(executable, source, before, after, duration, output_parent,
                              criterion, size, rights=None):
    if not before or not after or before == after or duration <= 0:
        raise ValueError("Choose two distinct clip IDs and a positive dissolve duration")
    original = digest(source)
    with tempfile.TemporaryDirectory(prefix="kiyoedit-transition-review-") as folder:
        work = Path(folder)
        cut, dissolve = work / "cut.catchim", work / "dissolve.catchim"
        with desktop(executable, source, work / "session", source.parent) as socket, DesktopClient(socket) as client:
            observed = client.request({"type": "transition.inspect", "before": before, "clip": after})
            if duration > observed["result"]["max_duration_ticks"]:
                raise ValueError("The review dissolve is longer than the native overlap")
            revision = observed["revision"]
            for amount, path in ((0, cut), (duration, dissolve)):
                receipt = client.request({"type": "actions.apply", "expected_revision": revision, "actions": [
                    {"type": "transition.set", "before": before, "clip": after, "duration_ticks": amount},
                ]})
                revision, timeline = observe(client)
                if revision != receipt["revision"]:
                    raise ValueError("The revision changed while preparing a transition draft")
                verify_stage("transition", receipt["result"], timeline)
                client.request({"type": "project.save", "expected_revision": revision, "path": str(path)})
        if digest(source) != original:
            raise ValueError("The source project changed while preparing the transition drafts")
        return prepare_review(executable, cut, dissolve, None, output_parent, criterion, size, rights)


def load_review(path):
    data = read_json(path)
    if data["schema"] != REVIEW or data["drafts"].keys() != set(CHOICES):
        raise ValueError("Invalid Catchim draft review")
    for label, files in data["drafts"].items():
        if files.keys() != set(DRAFT_FILES) or any(digest(path.parent / label / name) != expected
                                                  for name, expected in files.items()):
            raise ValueError(f"Draft {label} changed after the review was prepared")
    return data


def verify_sources(review):
    for path, expected in review["assets"].items():
        if digest(Path(path)) != expected:
            raise ValueError(f"Source media changed after review: {path}")


def label_review(review_path, choice, reviewer, output):
    if choice not in (*CHOICES, "tie") or not reviewer.strip():
        raise ValueError("Supply an explicit preference and reviewer ID")
    pinned = digest(review_path)
    review = load_review(review_path)
    if not review["rights"] or {item["path"] for item in review["rights"]} != set(review["assets"]):
        raise ValueError("Recording a training label requires rights for all source media")
    verify_sources(review)
    identical = review["drafts"]["A"]["edited.mp4"] == review["drafts"]["B"]["edited.mp4"]
    if identical and choice != "tie":
        raise ValueError("Identical renders may only receive a tie")
    if digest(review_path) != pinned:
        raise ValueError("The review changed while recording a label")
    record = {"schema": PREFERENCE, "review": os.path.relpath(review_path, output.parent),
              "review_sha256": pinned, "reviewer": reviewer.strip(), "choice": choice}
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".kiyoedit-label-") as folder:
        temp = Path(folder) / "label.json"
        write_json(temp, record)
        os.link(temp, output)
    return output


def finalize_review(executable, review_path, choice, output_parent, size=None, decision=None, *, expected_digest=None):
    if choice not in CHOICES:
        raise ValueError("Choose draft A or B")
    pinned = digest(review_path)
    if expected_digest is not None and expected_digest != pinned:
        raise ValueError("The review changed after the critic scored it")
    review = load_review(review_path)
    verify_sources(review)
    draft = review_path.parent / choice
    observed = read_json(draft / "report.json")["after"]
    with tempfile.TemporaryDirectory(dir=output_parent, prefix=".kiyoedit-final-") as folder:
        staging = Path(folder)
        report = render_project(executable, draft / "edited.catchim", {}, staging, size)
        if report["after"] != observed:
            raise ValueError("The final project differs from the reviewed timeline")
        verify_sources(review)
        if digest(review_path) != pinned:
            raise ValueError("The review changed during the final export")
        write_json(staging / "review-selection.json", {"review": str(review_path), "review_sha256": pinned,
                   "criterion": review["criterion"], "choice": choice, "decision": decision or {"type": "explicit"}})
        return publish_output(staging, output_parent)


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    sub = parser.add_subparsers(dest="command", required=True)
    prepare = sub.add_parser("prepare")
    alternatives = prepare.add_mutually_exclusive_group(required=True)
    alternatives.add_argument("--alternative", type=Path)
    alternatives.add_argument("--brief", type=Path)
    transition = sub.add_parser("prepare-transition")
    transition.add_argument("--before", required=True)
    transition.add_argument("--after", required=True)
    transition.add_argument("--dissolve-ticks", required=True, type=int)
    for command in (prepare, transition):
        command.add_argument("--project", required=True, type=Path)
        command.add_argument("--criterion", required=True)
        command.add_argument("--rights", type=Path)
    label = sub.add_parser("label")
    label.add_argument("--review", required=True, type=Path)
    label.add_argument("--choice", required=True, choices=(*CHOICES, "tie"))
    label.add_argument("--reviewer", required=True)
    label.add_argument("--output", required=True, type=Path)
    finalize = sub.add_parser("finalize")
    finalize.add_argument("--review", required=True, type=Path)
    finalize.add_argument("--choice", required=True, choices=CHOICES)
    for command in (prepare, transition, finalize):
        command.add_argument("--catchim", required=True, type=Path)
        command.add_argument("--output-parent", required=True, type=Path)
        command.add_argument("--size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
    args = parser.parse_args()
    try:
        if args.command == "label":
            result = label_review(args.review.resolve(strict=True), args.choice, args.reviewer, args.output.absolute())
        else:
            executable = args.catchim.resolve(strict=True)
            output = args.output_parent.resolve(strict=True)
            size = tuple(args.size) if args.size else None
            if args.command == "prepare":
                result = prepare_review(executable, args.project.resolve(strict=True),
                                        args.alternative.resolve(strict=True) if args.alternative else None,
                                        read_brief(args.brief.resolve(strict=True)) if args.brief else None,
                                        output, args.criterion, size, args.rights)
            elif args.command == "prepare-transition":
                result = prepare_transition_review(executable, args.project.resolve(strict=True),
                                                   args.before, args.after, args.dissolve_ticks,
                                                   output, args.criterion, size, args.rights)
            else:
                result = finalize_review(executable, args.review.resolve(strict=True), args.choice, output, size)
        print(result)
    except (OSError, ValueError, TypeError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit draft review: {error}\n")


if __name__ == "__main__":
    main()
