from fractions import Fraction
import hashlib
import json
from pathlib import Path
import tempfile
import unittest

from policy_models import ASSEMBLY_DECISIONS
from reviewed_cut_benchmark import SCHEMA, read_manifest, review_windows, summarize


class ReviewedCutBenchmarkTests(unittest.TestCase):
    def test_reference_markers_are_relative_to_nonoverlapping_windows(self):
        cut = {"start_frame": 200, "frames": 72, "cut_frame": 215}
        keep = {"start_frame": 300, "frames": 72, "cut_frame": None}
        windows = review_windows([cut, keep], 500, Fraction(24))
        self.assertEqual(windows[0].reference.cut, 15)
        self.assertEqual(windows[1].reference.task, "keep")
        with self.assertRaisesRegex(ValueError, "interior absolute frame"):
            review_windows([{**cut, "cut_frame": 200}, keep], 500, Fraction(24))
        with self.assertRaisesRegex(ValueError, "disjoint"):
            review_windows([cut, {**keep, "start_frame": 260}], 500, Fraction(24))
        with self.assertRaisesRegex(ValueError, "inside the film"):
            review_windows([cut, keep], 371, Fraction(24))

    def test_manifest_rejects_an_unreviewed_media_version(self):
        with tempfile.TemporaryDirectory() as temp:
            directory = Path(temp)
            media = directory / "movie.mp4"
            media.write_bytes(b"some other copy")
            manifest = directory / "references.json"
            manifest.write_text(json.dumps({"schema": SCHEMA, "films": [{
                "id": "movie", "file": media.name, "sha256": hashlib.sha256(b"reviewed copy").hexdigest(),
                "title": "Movie", "credit": "Test credit", "source_page": "https://example.org/movie",
                "source_url": "https://example.org/movie.mp4", "license_url": "https://creativecommons.org/licenses/by/3.0/",
            }]}), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "differs from the reviewed copy"):
                read_manifest(manifest, directory)

    def test_action_metrics_keep_false_edits_separate_from_forced_cut_ranking(self):
        rows = [
            self.row("split", 23, "split", 24, learned=24, rgb=23),
            self.row("split", 51, "keep", None, learned=55, rgb=50),
            self.row("keep", None, "trim-start", 10, learned=10, rgb=10),
        ]
        result = summarize(rows)
        self.assertEqual(result["reviewed_cuts"], 2)
        self.assertEqual(result["localized_splits"], 1)
        self.assertEqual(result["split_precision_within_two_frames"], 1.0)
        self.assertEqual(result["split_recall_within_two_frames"], 0.5)
        self.assertEqual(result["false_edit_rate_on_keep"], 1.0)
        self.assertEqual(result["forced_localization_on_cut_windows"]["learned_split_rank"]["mean_error_frames"], 2.5)
        self.assertEqual(result["forced_localization_on_cut_windows"]["adjacent_rgb"]["within_two_frames"], 1.0)

    def test_assembly_drop_predictions_count_as_false_edits(self):
        rows = [
            self.row("split", 23, "split", 24, learned=24, rgb=23),
            self.row("keep", None, "drop", None, learned=10, rgb=10),
        ]
        result = summarize(rows, ASSEMBLY_DECISIONS)
        self.assertEqual(result["confusion_matrix"]["keep"]["drop"], 1)
        self.assertEqual(result["false_edit_rate_on_keep"], 1.0)

    def row(self, reference_task, reference_cut, prediction_task, prediction_cut, *, learned, rgb):
        return {
            "reference": {"task": reference_task, "cut": reference_cut},
            "prediction": {"task": prediction_task, "cut": prediction_cut},
            "learned_split_rank": learned,
            "adjacent_rgb": rgb,
            "midpoint": 36,
        }
