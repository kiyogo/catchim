import json
from pathlib import Path
import tempfile
import unittest

import torch

from cut_policy import read_labels
from mix_policy import MIX_SCHEMA, fit, overlap, predict, read_mixes, sound


class MixTests(unittest.TestCase):
    def test_uses_overlap_in_timeline_space_and_retains_source_offsets(self):
        voice = sound({"path": "/source/voice.wav", "start_ticks": 60000, "source_in_ticks": 240000,
                       "duration_ticks": 240000, "gain_db": 0})
        bed = sound({"path": "/source/music.wav", "start_ticks": 120000, "source_in_ticks": 120000,
                     "duration_ticks": 360000, "gain_db": -10})
        self.assertEqual(overlap(voice, bed), (120000, 180000))
        self.assertEqual(voice.source_in + 120000 - voice.start, 300000)

    def test_latest_mix_annotation_can_share_a_journal_with_cut_examples(self):
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "journal.jsonl"
            timeline = {"start_ticks": 0, "duration_ticks": 240000, "source_in_ticks": 0}
            ids = {"project": "project", "scene": "scene"}
            voice = {**timeline, "path": "/source/voice.wav", "clip": "voice", "gain_db": 0}
            bed = {**timeline, "path": "/source/music.wav", "clip": "bed", "gain_db": -12}
            edit = {**voice, **ids, "fps": {"numerator": 24, "denominator": 1},
                    "schema": "kiyoedit.split/1", "operation": "split", "event_id": "split",
                    "cut_offset_ticks": 60000}
            mix = {**ids, "schema": MIX_SCHEMA, "operation": "mix", "event_id": "mix",
                   "reference": voice, "bed": bed}
            revised = {**mix, "event_id": "revision", "bed": {**bed, "gain_db": -19}}
            path.write_text("".join(json.dumps(item) + "\n" for item in (edit, mix, revised)), encoding="utf-8")
            sample, = read_mixes([path])
            self.assertEqual(sample.bed.gain, -19)
            cut, = read_labels([path])
            self.assertEqual(cut.cut, 12)

    def test_fits_gain_from_labels_and_clamps_out_of_range_predictions(self):
        rows = torch.tensor([[-2.0], [-1.0], [1.0], [2.0]], dtype=torch.float64)
        target = 3.0 * rows[:, 0] - 12
        weights, bias = fit(rows, target, .01)
        state = {"center": torch.zeros(1), "scale": torch.ones(1), "weights": weights, "bias": bias}
        self.assertAlmostEqual(float(predict(torch.tensor([2.0], dtype=rows.dtype), state)), -6, places=1)
        self.assertEqual(float(predict(torch.tensor([100.0], dtype=rows.dtype), state)), 12.0)


if __name__ == "__main__":
    unittest.main()
