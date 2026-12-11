"""Exercise decode, supervised training, held-out evaluation and VECP export with generated MP4s."""

import argparse
from fractions import Fraction
import json
from pathlib import Path
import random
import subprocess

import torch

from cut_policy import TASKS, Segment, TICKS, command, edit_action, envelope, suggest, test_checkpoint, train

FPS = 24
FRAMES = 72


def generate_examples(output, group, count, rng, task):
    output.mkdir()
    log = output / "edits.jsonl"
    examples = []
    with log.open("x", encoding="utf-8") as journal:
        for index in range(count):
            center = rng.randrange(14, 59)
            palette = [[rng.randrange(24, 232) for _ in range(3)] for _ in range(2)]
            while sum(abs(a - b) for a, b in zip(*palette)) < 125:
                palette[1] = [rng.randrange(24, 232) for _ in range(3)]
            colors = ["0x" + bytes(color).hex() for color in palette]
            tones = rng.sample(range(200, 1400), 2)
            first = f"{center / FPS:.8f}"
            second = f"{(FRAMES - center) / FPS:.8f}"
            movie = output / f"clip-{index}.mp4"
            # Independently vary color, cut time, audio and scene-local pattern.
            first_video = f"color={colors[0]}:s=96x64:r={FPS},trim=end_frame={center}"
            next_video = f"color={colors[1]}:s=96x64:r={FPS},trim=end_frame={FRAMES-center}"
            graph = (
                f"{first_video},drawgrid=w=14:h=12:t=1:c=white@0.16[v0];"
                f"{next_video},drawgrid=w=17:h=11:t=1:c=black@0.18[v1];"
                f"sine=frequency={tones[0]}:sample_rate=48000:duration={first}[a0];"
                f"sine=frequency={tones[1]}:sample_rate=48000:duration={second}[a1];"
                "[v0][a0][v1][a1]concat=n=2:v=1:a=1[video][audio]"
            )
            command(["ffmpeg", "-v", "error", "-nostdin", "-filter_complex_threads", "1",
                     "-filter_complex", graph, "-map", "[video]", "-map", "[audio]",
                     "-c:v", "libx264", "-threads:v", "1", "-c:a", "aac", str(movie)])
            event = {
                "event_id": f"{group}/{index}", "project": f"{group}-{index}", "path": str(movie),
                "fps": {"numerator": FPS, "denominator": 1},
            }
            duration = FRAMES * TICKS // FPS
            boundary = center * TICKS // FPS
            if task == "split":
                event.update(schema="kiyoedit.split/1", operation="split", source_in_ticks=0,
                             duration_ticks=duration, cut_offset_ticks=boundary)
            else:
                before = {"source_in_ticks": 0, "duration_ticks": duration, "start_ticks": 0}
                after = ({"source_in_ticks": boundary, "duration_ticks": duration - boundary, "start_ticks": boundary}
                         if task == "trim-start" else {**before, "duration_ticks": boundary})
                event.update(schema="kiyoedit.trim/1", operation="trim", before=before, after=after)
            journal.write(json.dumps(event) + "\n")
            examples.append((movie, center))
    return log, examples


def export_with_policy(binary, movie, cut, output, task):
    open_project = {"type": "project.create", "fps": {"numerator": FPS, "denominator": 1}}
    make_clip = {"type": "actions.apply", "expected_revision": 0, "actions": [
        {"type": "media.import", "id": "input", "source": {"path": str(movie)}},
        {"type": "timeline.append", "id": "clip", "media": "input", "source": {"start": 0, "end": FRAMES}},
    ]}
    action = edit_action(task, "clip", Segment(movie, Fraction(FPS), 0, FRAMES), cut, FRAMES * TICKS // FPS)
    edit = {"type": "actions.apply", "expected_revision": 1, "actions": [action]}
    export = {"type": "export.video", "expected_revision": 2, "path": str(output), "width": 96, "height": 64}
    requests = [open_project, make_clip, edit, {"type": "timeline.inspect"}, export]
    result = subprocess.run([binary], text=True, check=True, capture_output=True,
                            input="".join(json.dumps(envelope(e)) + "\n" for e in requests))
    responses = [json.loads(line) for line in result.stdout.splitlines()]
    assert len(responses) == len(requests) and all("result" in entry for entry in responses), responses
    clips = responses[3]["result"]["timeline"]["video"]
    if task == "split":
        left, right = clips
        assert left["source"]["end"] == cut and right["source"]["start"] == cut
        frames = FRAMES
    else:
        clip, = clips
        assert clip["source"] == action["source"]
        frames = action["source"]["end"] - action["source"]["start"]
    metadata = command(["ffprobe", "-v", "error", "-show_entries", "stream=codec_type,nb_frames",
                        "-of", "json", str(output)])
    video, audio = json.loads(metadata)["streams"]
    assert video["codec_type"] == "video" and int(video["nb_frames"]) == frames
    assert audio["codec_type"] == "audio"
    return action


def verify_long_clip(checkpoint, output):
    movie = output / "long-clip.mp4"
    command(["ffmpeg", "-v", "error", "-nostdin",
             "-f", "lavfi", "-i", "color=0x7053b2:s=96x64:r=24:d=31.25",
             "-f", "lavfi", "-i", "color=0xd6643d:s=96x64:r=24:d=2.75",
             "-filter_complex", "[0:v][1:v]concat=n=2:v=1:a=0", "-c:v", "libx264", str(movie)])
    prediction = suggest(checkpoint, Segment(movie, Fraction(24), 0, 816))
    assert abs(prediction - 750) <= 2, prediction
    return {"duration_seconds": 34, "reference_frame": 750, "prediction_frame": prediction}


def main():
    torch.set_num_threads(2)
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--vecp", required=True, type=Path)
    parser.add_argument("--vision", choices=("rgb", "dinov2"), default="rgb")
    parser.add_argument("--task", choices=TASKS, default="split")
    args = parser.parse_args()
    output = args.out.resolve(strict=True)
    if any(output.iterdir()):
        parser.error("--out must be an empty directory")

    train_log, _ = generate_examples(output / "training", "train", 18, random.Random(131), args.task)
    validation_log, _ = generate_examples(output / "validation", "validation", 6, random.Random(166), args.task)
    test_log, test = generate_examples(output / "test", "test", 6, random.Random(493), args.task)
    checkpoint = output / "cut-policy.pt"
    summary = train([train_log], [validation_log], checkpoint, epochs=8, seed=2026,
                    semantic=args.vision == "dinov2", task=args.task)
    predictions = []
    for movie, cut in test:
        actual = suggest(checkpoint, Segment(movie, Fraction(FPS), 0, FRAMES))
        predictions.append({"video": str(movie), "reference_frame": cut, "prediction_frame": actual})
    held_out = test_checkpoint(checkpoint, [test_log])
    assert held_out["within_two_frames"] >= 5 / 6, (predictions, held_out)
    assert held_out["mean_error_frames"] < held_out["midpoint_mean_error_frames"], held_out
    action = export_with_policy(args.vecp.resolve(strict=True), test[0][0], predictions[0]["prediction_frame"],
                                output / "output.mp4", args.task)
    report = {"checkpoint": str(checkpoint), "fps": FPS, "frames": FRAMES, **summary, "test": held_out,
              "predictions": predictions, "executed_action": action,
              "long_clip_test": verify_long_clip(checkpoint, output)}
    (output / "evaluation.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
