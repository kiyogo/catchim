import json
from fractions import Fraction
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest

import torch

from transition_policy import example, metrics, read_transitions


def approved():
    return {
        "schema": "kiyoedit.transition/1", "operation": "transition", "event_id": "first",
        "project": "project", "scene": "scene", "fps": {"numerator": 30000, "denominator": 1001},
        "before": {"clip": "a", "path": "/source/a.mp4", "start_ticks": 0, "source_in_ticks": 48000,
                   "duration_ticks": 240000},
        "after": {"clip": "b", "path": "/source/b.mp4", "start_ticks": 180000, "source_in_ticks": 96000,
                  "duration_ticks": 240000},
        "duration_ticks": 36000, "max_duration_ticks": 60000,
    }


class TransitionTests(unittest.TestCase):
    def test_sampling_aligns_media_with_native_overlap_at_fractional_fps(self):
        row = approved()
        fps = Fraction(30000, 1001)
        pair = example(row["project"], row["before"], row["after"], 36000, 60000, fps)
        self.assertEqual([part.start_ticks for part in pair.windows], [228000, 96000])
        self.assertEqual([part.frames for part in pair.windows], [14, 14])
        with self.assertRaises(ValueError):
            example(row["project"], row["before"], row["after"], 60001, 60000, fps)

    def test_latest_native_approval_can_replace_a_dissolve_with_a_cut(self):
        first = approved()
        with TemporaryDirectory() as folder:
            path = Path(folder) / "mixed.jsonl"
            rows = ({"schema": "kiyoedit.grade/1"}, first, {**first, "event_id": "second", "duration_ticks": 0})
            path.write_text("\n".join(map(json.dumps, rows)), encoding="utf-8")
            pair, = read_transitions([path])
            self.assertEqual(pair.duration, 0)

    def test_metrics_track_false_dissolves_and_duration_error(self):
        row = approved()
        base = row["project"], row["before"], row["after"]
        samples = [example(*base, ticks, 60000, Fraction(24)) for ticks in (0, 36000)]
        report = metrics(torch.tensor([12000, 36000]), samples)
        self.assertEqual(report["false_dissolves"], 1)
        self.assertEqual(report["balanced_accuracy"], .5)
        self.assertEqual(report["mean_duration_error_ms"], 50.)
