import hashlib
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

import torch

import vision
from cut_policy import require_disjoint, save_checkpoint
from draft_critic import (
    FEATURE_ROW, FEATURE_TABLE, feature_input, feature_layout, identity, load_features, metrics,
    prepare, read_feature_row, read_preferences, write_feature_row,
)
from draft_review import CHOICES, DRAFT_FILES, REVIEW, digest, label_review, load_review, write_json


class DraftReviewTests(unittest.TestCase):
    def review(self, root, source_bytes, origin, project):
        root.mkdir()
        source = root / "source"
        source.write_bytes(source_bytes)
        drafts = {}
        for choice in CHOICES:
            folder = root / choice
            folder.mkdir()
            drafts[choice] = {}
            for name in DRAFT_FILES:
                path = folder / name
                path.write_text(choice, encoding="utf-8")
                drafts[choice][name] = digest(path)
        manifest = root / "review.json"
        write_json(manifest, {"schema": REVIEW, "criterion": "continuity", "project": project, "scene": "scene",
                              "drafts": drafts, "assets": {str(source): digest(source)},
                              "rights": [{"path": str(source), "origin": origin, "license": "CC0"}]})
        return manifest, source

    def test_preference_preserves_hash_and_refuses_render_replacement(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            review, _ = self.review(root / "review", b"original", "source-a", "project-a")
            label = root / "label.json"
            label_review(review, "A", "reviewer", label)
            self.assertEqual(read_preferences([label])[0][0].choice, "A")
            with self.assertRaises(FileExistsError):
                label_review(review, "B", "reviewer", label)
            (review.parent / "A" / "edited.mp4").write_bytes(b"changed draft")
            with self.assertRaisesRegex(ValueError, "Draft A changed"):
                load_review(review)

    def test_reviews_with_transcoded_copies_of_same_origin_cannot_cross_splits(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            entries = []
            for suffix in ("first", "second"):
                review, _ = self.review(root / suffix, suffix.encode(), "shared-original", suffix)
                label = root / (suffix + ".json")
                label_review(review, "B", suffix, label)
                entries.append(read_preferences([label])[0])
            with self.assertRaisesRegex(ValueError, "share media"):
                require_disjoint(*(identity(group) for group in entries))

    def test_preference_capture_checks_sources_and_metrics_separate_ties(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            review, source = self.review(root / "review", b"original", "source", "project")
            label_review(review, "tie", "reviewer-1", root / "tie.json")
            label_review(review, "B", "reviewer-2", root / "decided.json")
            entries, _ = read_preferences([root / "tie.json", root / "decided.json"])
            self.assertEqual(metrics(torch.tensor([1., -1.]), entries)["correct"], 1)
            self.assertEqual(metrics(torch.tensor([1., -1.]), entries)["ties"], 1)
            source.write_bytes(b"modified")
            with self.assertRaisesRegex(ValueError, "Source media changed"):
                label_review(review, "A", "reviewer-3", root / "bad.json")

    def test_rendered_feature_cache_rejects_damaged_rows(self):
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "row.f32"
            row = torch.arange(FEATURE_ROW.size // 4, dtype=torch.float32) / 4
            self.assertIsNone(read_feature_row(path))
            write_feature_row(path, row)
            torch.testing.assert_close(read_feature_row(path), row, rtol=0, atol=0)
            data = path.read_bytes()
            path.write_bytes(bytes([data[0] ^ 1]) + data[1:])
            self.assertIsNone(read_feature_row(path))
            write_feature_row(path, row)
            torch.testing.assert_close(read_feature_row(path), row, rtol=0, atol=0)

    def test_feature_table_requires_the_pinned_renders(self):
        with TemporaryDirectory() as tmp:
            root = Path(tmp)
            review, _ = self.review(root / "review", b"original", "source-a", "project-a")
            label = label_review(review, "A", "reviewer", root / "label.json")
            entries, _ = read_preferences([label])
            row = torch.arange(FEATURE_ROW.size // 4, dtype=torch.float32)
            key = hashlib.sha256(feature_input(entries[0])).hexdigest()
            table = root / "features.pt"
            state = {"schema": FEATURE_TABLE, "vision": vision.NAME, "layout": feature_layout(),
                     "rows": {key: row}}
            save_checkpoint(table, state)
            loaded = load_features(table)
            torch.testing.assert_close(prepare(entries, feature_table=loaded), row[None, :], rtol=0, atol=0)
            with self.assertRaisesRegex(ValueError, "missing the pinned renders"):
                prepare(entries, feature_table={})
            wrong = root / "wrong-layout.pt"
            save_checkpoint(wrong, {**state, "layout": "incompatible"})
            with self.assertRaisesRegex(ValueError, "different rendered-feature extractor"):
                load_features(wrong)
