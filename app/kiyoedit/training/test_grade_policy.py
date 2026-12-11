import json
from pathlib import Path
import tempfile
import unittest

import torch

from cut_policy import GRADE_SCHEMA, read_labels
from grade_policy import native_grade, parameter_mae, read_grades
from policy_models import fit_ridge


class GradeTests(unittest.TestCase):
    def test_effect_math_preserves_neutral_pixels_and_scales_exposure(self):
        pixels = torch.tensor([[.12, .25, .35]], dtype=torch.float64)
        neutral = torch.zeros(3, dtype=torch.float64)
        torch.testing.assert_close(native_grade(pixels, neutral), pixels)
        settings = torch.tensor([1., 0., 0.], dtype=torch.float64)
        torch.testing.assert_close(native_grade(pixels, settings), pixels * 2)

    def test_ridge_bias_is_fit_separately_for_each_control(self):
        points = torch.tensor([[-1.], [0.], [1.]], dtype=torch.float64)
        labels = torch.cat((points * .5 + 1, points * -.3, points * .1 - .5), dim=1)
        weights, bias = fit_ridge(points, labels, 1e-8)
        error = parameter_mae(points @ weights + bias, labels)
        self.assertLess(max(error.values()), 1e-8)

    def test_multitask_journal_keeps_latest_grade_approval(self):
        a = {"clip": "clean", "path": "/licensed/reference.mkv", "source_in_ticks": 0,
             "duration_ticks": 240000, "grade": {}}
        b = {**a, "clip": "target", "path": "/licensed/target.mkv",
             "grade": {"exposure": .1, "saturation": .0, "temperature": -.2}}
        ids = {"project": "p", "scene": "s"}
        first = {**ids, "schema": GRADE_SCHEMA, "operation": "grade", "event_id": "grade",
                 "reference": a, "target": b}
        second = {**first, "event_id": "second", "target": {**b, "grade": {**b["grade"], "exposure": .6}}}
        cut = {**b, **ids, "schema": "kiyoedit.split/1", "operation": "split", "event_id": "split",
               "fps": {"numerator": 24, "denominator": 1}, "cut_offset_ticks": 60000}
        with tempfile.TemporaryDirectory() as temp:
            path = Path(temp) / "labels.jsonl"
            path.write_text("".join(json.dumps(item) + "\n" for item in (first, cut, second)), encoding="utf-8")
            sample, = read_grades([path])
            self.assertEqual(sample.grade, (.6, .0, -.2))
            result, = read_labels([path])
            self.assertEqual(result.cut, 12)


if __name__ == "__main__":
    unittest.main()
