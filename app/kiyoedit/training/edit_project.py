"""Run trained KiyoEdit policies against a private copy of a native project."""

import argparse
from contextlib import contextmanager, suppress
from fractions import Fraction
import json
import math
import os
from pathlib import Path
import shutil
import signal
import subprocess
import tempfile
import time

import torch

import duck_policy
import grade_policy
import mix_policy
import sequence_policy
import transition_policy
from cut_policy import DesktopClient, TICKS, apply_desktop, command, export_dimensions, input_args, publish_desktop


def fields(obj, name, required, optional=()):
    if not isinstance(obj, dict) or set(required) - obj.keys() or obj.keys() - set((*required, *optional)):
        raise ValueError(f"Invalid fields in {name}")


def read_brief(path):
    brief = json.loads(path.read_text(encoding="utf-8"))
    stages = ("cut", "order", "grade", "transition", "audio")
    fields(brief, "brief", ("schema",), stages)
    if brief["schema"] != "kiyoedit.edit/1" or len(brief) < 2:
        raise ValueError("Use a kiyoedit.edit/1 brief with at least one editing stage")
    optional = {"cut": ("clips", "close_gaps"), "order": ("anchor_audio",),
                "grade": ("targets",), "transition": (), "audio": ("duck_checkpoint",)}
    required = {"cut": (), "order": (), "grade": ("reference",),
                "transition": ("pairs",), "audio": ("foreground", "background")}
    for name in stages:
        if name not in brief:
            continue
        stage = brief[name]
        fields(stage, name, ("checkpoint", *required[name]), optional[name])
        for key in ("checkpoint", "duck_checkpoint"):
            if key in stage:
                stage[key] = (path.parent / stage[key]).resolve(strict=True)
                if not stage[key].is_file():
                    raise ValueError(f"{name}.{key} must be a checkpoint file")
        for key in ("close_gaps", "anchor_audio"):
            if key in stage and type(stage[key]) is not bool:
                raise ValueError(f"{name}.{key} must be a boolean")
        for key in ("clips", "targets"):
            if key in stage:
                ids = stage[key]
                if not isinstance(ids, list) or not ids or not all(isinstance(i, str) and i for i in ids):
                    raise ValueError(f"{name}.{key} must be a nonempty list of clip IDs")
        for key in ("foreground", "background"):
            if key in stage and not (isinstance(stage[key], str) and stage[key]):
                raise ValueError(f"audio.{key} must be a clip ID")
        if name == "transition":
            pairs = stage["pairs"]
            if (not isinstance(pairs, list) or not pairs
                    or not all(isinstance(pair, list) and len(pair) == 2 and pair[0] != pair[1]
                               and all(isinstance(ident, str) and ident for ident in pair) for pair in pairs)):
                raise ValueError("transition.pairs must contain outgoing and incoming clip IDs")
            if len({after for _, after in pairs}) != len(pairs):
                raise ValueError("Choose distinct incoming clips for transitions")
        if name == "grade":
            reference = stage["reference"]
            fields(reference, "grade.reference", ("path",), ("source_in_ticks", "duration_ticks"))
            stage["reference"] = grade_policy.shot({
                "path": str((path.parent / reference["path"]).resolve(strict=True)),
                "source_in_ticks": reference.get("source_in_ticks", 0),
                "duration_ticks": reference.get("duration_ticks", TICKS),
            })
    return brief


@contextmanager
def desktop(executable, project, runtime, cwd):
    runtime.mkdir(mode=0o700)
    private_project = runtime / "input.catchim"
    shutil.copyfile(project, private_project)
    env = {**os.environ, "QT_QPA_PLATFORM": "offscreen", "TMPDIR": str(runtime)}
    for key in ("CONFIG", "CACHE", "DATA", "STATE", "RUNTIME"):
        private = runtime / key.lower()
        private.mkdir(mode=0o700)
        env["XDG_RUNTIME_DIR" if key == "RUNTIME" else f"XDG_{key}_HOME"] = str(private)
    path = runtime / "catchim.log"
    with path.open("wb") as log, subprocess.Popen(
        [executable, "--vecp", "--open-project", private_project], cwd=cwd, env=env,
        stdin=subprocess.DEVNULL, stdout=log, stderr=subprocess.STDOUT, start_new_session=True,
    ) as process:
        try:
            deadline = time.monotonic() + 20
            with path.open("rb") as stream:
                while process.poll() is None and time.monotonic() < deadline:
                    position = stream.tell()
                    line = stream.readline()
                    if not line.endswith(b"\n"):
                        stream.seek(position)
                        time.sleep(.05)
                        continue
                    if line.startswith(b"VECP_SOCKET="):
                        yield os.fsdecode(line.removeprefix(b"VECP_SOCKET=").rstrip(b"\r\n"))
                        return
                stream.seek(max(0, path.stat().st_size - 1600))
                tail = stream.read().decode(errors="replace").strip()
            raise ValueError(f"Catchim did not start a VECP session (exit={process.poll()})\n{tail}")
        finally:
            if process.poll() is None:
                with suppress(ProcessLookupError):
                    os.killpg(process.pid, signal.SIGTERM)
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    with suppress(ProcessLookupError):
                        os.killpg(process.pid, signal.SIGKILL)
                    process.wait()


def observe(client):
    reply = client.request({"type": "timeline.inspect"})
    timeline = reply["result"]
    timeline.pop("selected_clips", None)
    return reply["revision"], timeline


def apply_stage(name, stage, client):
    checkpoint = stage["checkpoint"]
    if name == "cut":
        ids = stage.get("clips")
        return apply_desktop(checkpoint, client, clip_id=ids, scene=ids is None,
                             close_gaps=stage.get("close_gaps", False))
    if name == "order":
        return sequence_policy.apply(checkpoint, client, None, None, anchor_audio=stage.get("anchor_audio", False))
    if name == "grade":
        return grade_policy.apply_grades(checkpoint, client, stage["reference"], stage.get("targets"))
    if name == "transition":
        return transition_policy.apply(checkpoint, client, stage["pairs"])
    foreground, background = stage["foreground"], stage["background"]
    if "duck_checkpoint" in stage:
        return duck_policy.apply(stage["duck_checkpoint"], checkpoint, client, foreground, background, None, None)
    return mix_policy.apply(checkpoint, client, foreground, background, None, None)


def verify_stage(name, result, timeline):
    clips = {clip["id"]: clip for track in timeline["tracks"] for clip in track["clips"]}
    if name == "cut":
        decisions = result.get("decisions", [result])
        actions = [item["action"] for item in decisions if item["action"] is not None]
        receipt = result.get("response", {}).get("result", {})
        edits = receipt.get("actions", [receipt]) if actions else []
        if actions and "close_gaps" in result:
            edits = edits[:-1]
        for action, edit in zip(actions, edits, strict=True):
            ident = action["clip"]
            if action["type"] == "timeline.delete" and ident in clips:
                raise ValueError(f"Deleted clip {ident} is still present")
            if action["type"] == "timeline.split" and not {ident, action["right"]} <= clips.keys():
                raise ValueError(f"Split clips for {ident} are missing")
            if action["type"] == "timeline.trim" and any(clips[ident][key] != edit[key]
                                                         for key in ("start_ticks", "duration_ticks", "source_in_ticks")):
                raise ValueError(f"The observed trim differs for clip {ident}")
    elif name == "order":
        main, = (track for track in timeline["tracks"] if track["id"] == timeline["main_track"])
        if [clip["id"] for clip in main["clips"]] != result["clips"]:
            raise ValueError("The observed video order differs from the applied order")
    elif name == "grade":
        for grade in result["grades"]:
            if clips[grade["clip"]].get("color_grade") != grade["params"]:
                raise ValueError(f"The observed grade differs for clip {grade['clip']}")
    elif name == "transition":
        for move in result["transitions"]:
            if clips[move["clip"]].get("dissolve_ticks") != move["duration_ticks"]:
                raise ValueError(f"The observed transition differs for clip {move['clip']}")
    else:
        bed = clips[result["bed"]]
        if "gain_db" in result:
            if not math.isclose(bed["static_audio"]["gain_db"], result["gain_db"], abs_tol=1e-6):
                raise ValueError("The observed background gain differs from the applied gain")
        elif bed.get("audio_gain_points", []) != result["points"]:
            raise ValueError("The observed background keyframes differ from the applied keyframes")


def verify_export(path, frames, dimensions, fps, require_audio):
    probe = json.loads(command(["ffprobe", "-v", "error", "-count_packets", *input_args(path, "mov"),
                               "-show_entries", "stream=codec_type,codec_name,width,height,avg_frame_rate,nb_read_packets",
                               "-of", "json"]))
    videos = [stream for stream in probe["streams"] if stream["codec_type"] == "video"]
    if len(videos) != 1:
        raise ValueError("Expected one video stream in the exported MP4")
    video = videos[0]
    if (video["codec_name"] != "h264" or (video["width"], video["height"]) != dimensions
            or int(video["nb_read_packets"]) != frames or Fraction(video["avg_frame_rate"]) != fps):
        raise ValueError("The exported video does not match the requested size, frame count or rate")
    if require_audio and not any(s["codec_type"] == "audio" and s["codec_name"] == "aac"
                                 and int(s["nb_read_packets"]) > 0 for s in probe["streams"]):
        raise ValueError("The edited project exported without AAC audio")
    return probe


def render_project(executable, source, brief, staging, size=None):
    if not source.is_file():
        raise ValueError("Choose a saved project")
    with tempfile.TemporaryDirectory(prefix="kiyoedit-") as runtime:
        runtime = Path(runtime)
        saved, video = staging / "edited.catchim", staging / "edited.mp4"
        report = {"source": str(source), "stages": {}}
        with desktop(executable, source, runtime / "apply", source.parent) as socket, DesktopClient(socket) as client:
            caps = client.request({"type": "capabilities"})["result"]
            if not {"project.save", "export.video"} <= set(caps["requests"]):
                raise ValueError("Catchim must support project save and native export")
            first, timeline = observe(client)
            revision = first
            dimensions = export_dimensions(timeline, size)
            report["before"] = timeline
            for name in ("cut", "order", "grade", "transition", "audio"):
                if name not in brief:
                    continue
                try:
                    result = apply_stage(name, brief[name], client)
                    revision, timeline = observe(client)
                    if result["revision"] != revision:
                        raise ValueError("The revision changed between apply and readback")
                    verify_stage(name, result, timeline)
                    report["stages"][name] = result
                except (OSError, ValueError, TypeError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
                    raise ValueError(f"{name}: {error}") from error
            published = publish_desktop(client, {"revision": revision}, first, saved, video, dimensions)

        with desktop(executable, saved, runtime / "verify", source.parent) as socket, DesktopClient(socket) as client:
            _, reopened = observe(client)
        if reopened != timeline:
            raise ValueError("The reopened project differs from the final observed timeline")
        rate = timeline["fps"]
        frames = published["export"]["result"]["duration_frames"]
        report["mp4"] = verify_export(video, frames, dimensions, Fraction(rate["numerator"], rate["denominator"]),
                                      "audio" in brief)
        report["after"] = timeline
        (staging / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
        return report



def publish_output(staging, output_parent, prefix="kiyoedit-"):
    destination = Path(tempfile.mkdtemp(dir=output_parent, prefix=prefix))
    try:
        staging.replace(destination)
    except BaseException:
        destination.rmdir()
        raise
    return destination


def edit_project(executable, source, brief, output_parent, size=None):
    with tempfile.TemporaryDirectory(dir=output_parent, prefix=".kiyoedit-") as staging:
        staging = Path(staging)
        render_project(executable, source, brief, staging, size)
        return publish_output(staging, output_parent)


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--catchim", type=Path, required=True)
    parser.add_argument("--project", type=Path, required=True)
    parser.add_argument("--brief", type=Path, required=True)
    parser.add_argument("--output-parent", type=Path, required=True)
    parser.add_argument("--size", type=int, nargs=2, metavar=("WIDTH", "HEIGHT"))
    args = parser.parse_args()
    try:
        result = edit_project(args.catchim.resolve(strict=True), args.project.resolve(strict=True),
                              read_brief(args.brief.resolve(strict=True)), args.output_parent.resolve(strict=True),
                              tuple(args.size) if args.size else None)
        print(result)
    except (OSError, ValueError, TypeError, KeyError, RuntimeError, subprocess.TimeoutExpired) as error:
        parser.exit(1, f"KiyoEdit project: {error}\n")


if __name__ == "__main__":
    main()
