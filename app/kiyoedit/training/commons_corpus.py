"""Build a reproducible, source-disjoint edit benchmark from licensed Commons clips."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import math
import os
from pathlib import Path
import random
import re
import shutil
import tempfile
from urllib.parse import urlsplit
import urllib.request

from cut_policy import TICKS, command

FPS = 24
FRAMES = 72
PARTITIONS = ("train", "validation", "test")
LICENSES = {
    "CC BY 4.0": "/licenses/by/4.0",
    "CC0": "/publicdomain/zero/1.0",
}


def commons_media_url(url):
    parts = urlsplit(url)
    return (parts.scheme == "https" and parts.netloc == "upload.wikimedia.org"
            and parts.path.startswith("/wikipedia/commons/"))


def read_sources(manifest):
    document = json.loads(manifest.read_text(encoding="utf-8"))
    if document["schema"] != "kiyoedit.commons-sources/1":
        raise ValueError("Unsupported source manifest")
    groups = {partition: [] for partition in PARTITIONS}
    memberships = {}
    ids, hashes = set(), set()
    for source in document["sources"]:
        ident, digest, creator = source["id"], source["sha1"], source["author"]
        partition = source["partition"]
        if (not re.fullmatch(r"[A-Za-z0-9_-]{1,64}", ident) or
                not re.fullmatch(r"[0-9a-f]{40}", digest) or not creator.strip() or
                type(source["bytes"]) is not int or source["bytes"] <= 0 or
                not math.isfinite(source["seconds"]) or source["seconds"] < 3.35 or
                partition not in groups or ident in ids or digest in hashes):
            raise ValueError("Invalid source ID, hash, creator or partition")
        license_url = urlsplit(source["license_url"])
        license_path = re.sub(r"/deed\.[A-Za-z-]+$", "", license_url.path.rstrip("/"))
        if (not source["page"].startswith("https://commons.wikimedia.org/wiki/File:") or
                not commons_media_url(source["download"]) or
                license_url.scheme not in ("http", "https") or license_url.netloc != "creativecommons.org" or
                LICENSES.get(source["license"]) != license_path):
            raise ValueError(f"Unverified source license for {ident}")
        if memberships.setdefault(creator.casefold(), partition) != partition:
            raise ValueError(f"Creator appears in multiple partitions: {creator}")
        ids.add(ident)
        hashes.add(digest)
        groups[partition].append(source)
    if any(len(sources) < 2 or len(sources) % 2 for sources in groups.values()):
        raise ValueError("Each partition needs an even count of at least two sources")
    return groups


def check_source(path, source):
    if not path.is_file() or path.stat().st_size != source["bytes"]:
        raise ValueError(f"Missing source or source size changed: {source['id']}")
    with path.open("rb") as stream:
        if hashlib.file_digest(stream, "sha1").hexdigest() != source["sha1"]:
            raise ValueError(f"Source hash changed: {source['id']}")


class CommonsRedirect(urllib.request.HTTPRedirectHandler):
    def redirect_request(self, req, fp, code, msg, headers, newurl):
        if not commons_media_url(newurl):
            raise ValueError("Commons media redirected outside the upload service")
        return super().redirect_request(req, fp, code, msg, headers, newurl)


def download_source(source, raw):
    path = raw / source["id"]
    if not path.exists():
        request = urllib.request.Request(source["download"], headers={
            "User-Agent": "KiyoEdit/0.1 open video benchmark (https://github.com/kiyogo/catchim)",
        })
        opener = urllib.request.build_opener(CommonsRedirect())
        with opener.open(request, timeout=60) as response, tempfile.NamedTemporaryFile(dir=raw) as staging:
            remaining = source["bytes"]
            while chunk := response.read(min(1024 * 1024, remaining + 1)):
                if len(chunk) > remaining:
                    raise ValueError(f"Source exceeds its manifest size: {source['id']}")
                staging.write(chunk)
                remaining -= len(chunk)
            staging.flush()
            check_source(Path(staging.name), source)
            os.link(staging.name, path)
    else:
        check_source(path, source)


def normalized_clip(source, output, start):
    probe = json.loads(command(["ffprobe", "-v", "error", "-protocol_whitelist", "file", "-show_entries",
                                "stream=codec_type", "-of", "json", str(source)]))
    has_audio = any(stream["codec_type"] == "audio" for stream in probe["streams"])
    args = ["-ss", f"{start:.6f}", "-protocol_whitelist", "file", "-i", str(source)]
    if not has_audio:
        args += ["-f", "lavfi", "-i", "anullsrc=r=48000:cl=mono"]
    args += ["-map", "0:V:0", "-map", "0:a:0" if has_audio else "1:a:0",
             "-vf", "fps=24:start_time=0,scale=160:96:force_original_aspect_ratio=decrease:force_divisible_by=2,"
                    "pad=160:96:(ow-iw)/2:(oh-ih)/2,setsar=1", "-af", "apad"]
    encode(args, output)


def encode(args, output):
    command(["ffmpeg", "-v", "error", "-nostdin", "-filter_threads", "1",
             "-filter_complex_threads", "1", *args, "-t", str(FRAMES / FPS),
             "-c:v", "libx264", "-threads:v", "1", "-pix_fmt", "yuv420p",
             "-ac", "1", "-ar", "48000", "-c:a", "aac", str(output)])


def check_example(output):
    probe = json.loads(command(["ffprobe", "-v", "error", "-show_entries", "stream=codec_type,nb_frames",
                                "-of", "json", str(output)]))
    streams = {stream["codec_type"]: stream for stream in probe["streams"]}
    if streams.get("video", {}).get("nb_frames") != str(FRAMES) or "audio" not in streams:
        raise ValueError(f"Expected {FRAMES} video frames and an audio stream: {output.name}")


def edited_clip(first, second, output, decision, boundary):
    seconds = f"{boundary / FPS:.9f}"
    if decision == "keep":
        shutil.copyfile(first, output)
        return
    args = ["-i", str(first)]
    if decision == "split":
        args += ["-i", str(second)]
        remainder = f"{(FRAMES - boundary) / FPS:.9f}"
        graph = (
            f"[0:v]trim=end_frame={boundary},setpts=PTS-STARTPTS[v0];"
            f"[1:v]trim=end_frame={FRAMES - boundary},setpts=PTS-STARTPTS[v1];"
            f"[0:a]atrim=end={seconds},asetpts=PTS-STARTPTS[a0];"
            f"[1:a]atrim=end={remainder},asetpts=PTS-STARTPTS[a1];"
            "[v0][a0][v1][a1]concat=n=2:v=1:a=1[video][audio]"
        )
        args += ["-filter_complex", graph, "-map", "[video]", "-map", "[audio]"]
    elif decision == "trim-start":
        args += ["-vf", f"tpad=start={boundary}:start_mode=clone",
                 "-af", f"adelay={boundary * 48_000 // FPS}S:all=1"]
    else:
        args += ["-vf", f"trim=end_frame={boundary},tpad=stop={FRAMES-boundary}:stop_mode=clone",
                 "-af", f"atrim=end={seconds},apad"]
    encode(args, output)


def label(path, project, decision, boundary):
    ticks = FRAMES * TICKS // FPS
    mark = boundary * TICKS // FPS
    common = {"project": project, "event_id": path.stem, "path": str(path),
              "fps": {"numerator": FPS, "denominator": 1}}
    if decision == "keep":
        return dict(common, schema="kiyoedit.keep/1", operation="keep",
                    source_in_ticks=0, duration_ticks=ticks)
    if decision == "split":
        return dict(common, schema="kiyoedit.split/1", operation="split",
                    source_in_ticks=0, duration_ticks=ticks, cut_offset_ticks=mark)
    after = {"source_in_ticks": mark, "duration_ticks": ticks - mark} if decision == "trim-start" else {
        "source_in_ticks": 0, "duration_ticks": mark,
    }
    return dict(common, schema="kiyoedit.trim/1", operation="trim",
                before={"source_in_ticks": 0, "duration_ticks": ticks}, after=after)


def write_jsonl(path, entries):
    with path.open("x", encoding="utf-8") as stream:
        for entry in entries:
            stream.write(json.dumps(entry, ensure_ascii=False) + "\n")


def build_partition(name, sources, raw, staging, destination, rng):
    directory = staging / name
    directory.mkdir()
    labels, provenance = [], []
    for index in range(0, len(sources), 2):
        pair = sources[index:index + 2]
        project = f"commons-{name}-{index // 2 + 1:02d}"
        for variant in range(3 if name == "train" else 1):
            starts = [round(rng.uniform(.10, max(.10, float(src["seconds"]) - 3.25)), 6) for src in pair]
            with tempfile.TemporaryDirectory(dir=staging) as intermediate:
                clips = [Path(intermediate) / f"{side}.mp4" for side in ("left", "right")]
                for src, out, start in zip(pair, clips, starts, strict=True):
                    normalized_clip(raw / src["id"], out, start)
                for action, base in (("keep", 0), ("split", 0), ("trim-start", 0), ("trim-end", 1)):
                    cut = rng.randrange(18, FRAMES - 17)
                    filename = f"{project}-{variant + 1}-{action}.mp4"
                    sample = directory / filename
                    edited_clip(clips[base], clips[1], sample, action, cut)
                    check_example(sample)
                    labels.append(label(destination / name / filename, project, action, cut))
                    indexes = (0, 1) if action == "split" else (base,)
                    provenance.append({
                        "path": f"{name}/{filename}", "derived_action": action,
                        "boundary_frame": None if action == "keep" else cut,
                        "sources": [{"id": pair[i]["id"], "start_seconds": starts[i]} for i in indexes],
                    })
    write_jsonl(directory / "edits.jsonl", labels)
    return provenance


def build(manifest, raw, output, seed, download=False):
    output = output.absolute()
    if output.exists() or output.is_symlink():
        raise ValueError("Use a new dataset path")
    groups = read_sources(manifest)
    sources = [source for items in groups.values() for source in items]
    if download:
        raw.mkdir(parents=True, exist_ok=True)
        with ThreadPoolExecutor(4) as workers:
            for _ in workers.map(lambda source: download_source(source, raw), sources):
                pass
    else:
        for source in sources:
            check_source(raw / source["id"], source)
    rng = random.Random(seed)
    with tempfile.TemporaryDirectory(prefix="commons-corpus-", dir=output.parent) as temp:
        staging = Path(temp) / "dataset"
        staging.mkdir()
        all_provenance = []
        for name, partition_sources in groups.items():
            all_provenance.extend(build_partition(name, partition_sources, raw.absolute(), staging, output, rng))
        (staging / "sources.json").write_text(json.dumps({
            "schema": "kiyoedit.commons-sources/1", "sources": sources,
        }, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
        write_jsonl(staging / "provenance.jsonl", all_provenance)
        (staging / "dataset.json").write_text(json.dumps({
            "schema": "kiyoedit.commons-benchmark/1",
            "seed": seed,
            "fps": FPS,
            "frames_per_example": FRAMES,
            "labels": "programmatic edit tasks with downloaded footage",
            "source_partitions": {name: len(sources) for name, sources in groups.items()},
        }, indent=2) + "\n", encoding="utf-8")
        staging.rename(output)
    return output


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--raw", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--seed", type=int, default=824)
    parser.add_argument("--download", action="store_true", help="Fetch missing, verified Commons source files")
    args = parser.parse_args()
    try:
        print(build(args.manifest, args.raw, args.output, args.seed, args.download))
    except (OSError, KeyError, TypeError, ValueError) as error:
        parser.exit(1, f"KiyoEdit corpus: {error}\n")


if __name__ == "__main__":
    main()
