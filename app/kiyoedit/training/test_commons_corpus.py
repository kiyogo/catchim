import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

from commons_corpus import PARTITIONS, build, check_source, read_sources


class CommonsCorpusTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name)
        self.manifest = self.root / "sources.json"
        self.sources = []
        for partition in PARTITIONS:
            for index in range(2):
                name = f"{partition}-{index}"
                content = name.encode()
                (self.root / name).write_bytes(content)
                self.sources.append({
                    "id": name, "author": name, "partition": partition,
                    "sha1": hashlib.sha1(content).hexdigest(), "bytes": len(content), "seconds": 4.5,
                    "page": "https://commons.wikimedia.org/wiki/File:Media.webm",
                    "download": "https://upload.wikimedia.org/wikipedia/commons/a/b/Media.webm",
                    "license": "CC0", "license_url": "http://creativecommons.org/publicdomain/zero/1.0/deed.en",
                })

    def save_manifest(self):
        self.manifest.write_text(json.dumps({"schema": "kiyoedit.commons-sources/1", "sources": self.sources}),
                                 encoding="utf-8")

    def test_local_footage_must_match_manifest_digest(self):
        self.save_manifest()
        train = read_sources(self.manifest)["train"]
        source = train[0]
        path = self.root / source["id"]
        check_source(path, source)
        path.write_bytes(b"X" * source["bytes"])
        with self.assertRaisesRegex(ValueError, "Source hash changed"):
            check_source(path, source)

    def test_sources_reject_unverified_license_and_cross_partition_creator(self):
        first = self.sources[0]
        first["license_url"] = "https://unrelated.example/publicdomain/zero/1.0/"
        self.save_manifest()
        with self.assertRaisesRegex(ValueError, "Unverified source license"):
            read_sources(self.manifest)
        first["license_url"] = "https://creativecommons.org/publicdomain/zero/1.0/"
        first["author"] = self.sources[-1]["author"]
        self.save_manifest()
        with self.assertRaisesRegex(ValueError, "Creator appears in multiple partitions"):
            read_sources(self.manifest)

    @unittest.skipUnless(shutil.which("ffmpeg") and shutil.which("ffprobe"), "FFmpeg is needed to build a corpus")
    def test_built_catalog_covers_every_source_referenced_by_provenance(self):
        for source, color in zip(self.sources, ("red", "white", "green", "blue", "black", "yellow"), strict=True):
            asset = self.root / source["id"]
            subprocess.run(["ffmpeg", "-v", "error", "-nostdin", "-y", "-f", "lavfi", "-i",
                            f"color={color}:s=32x24:r=24:d=4.5", "-c:v", "libx264", "-threads:v", "1",
                            "-f", "mp4", str(asset)], check=True)
            content = asset.read_bytes()
            source.update(sha1=hashlib.sha1(content).hexdigest(), bytes=len(content))
        self.save_manifest()

        output = build(self.manifest, self.root, self.root / "corpus", seed=12012)
        catalog = read_sources(output / "sources.json")
        self.assertEqual(catalog, read_sources(self.manifest))
        exported_ids = {source["id"] for group in catalog.values() for source in group}
        used_ids = set()
        for line in (output / "provenance.jsonl").read_text(encoding="utf-8").splitlines():
            used_ids.update(source["id"] for source in json.loads(line)["sources"])
        self.assertEqual(exported_ids, used_ids)
