import unittest

import torch

from duck_policy import HOP, approved_labels, calibrate, envelope


class DuckTests(unittest.TestCase):
    def test_labels_use_clip_local_time_and_linear_gain(self):
        labels = approved_labels(((0, 0), (HOP, 0), (2 * HOP, -12), (4 * HOP, -12), (6 * HOP, 0)),
                                 HOP, 5)
        self.assertEqual(labels.tolist(), [True, True, True, True, False])

    def test_curve_releases_and_does_not_duck_on_an_isolated_hop(self):
        flags = torch.tensor([True, False, False, True, True, True, False] + [False] * 9)
        points = envelope(flags, HOP, 20 * HOP, -2, -16)
        self.assertEqual(points[0], {"time_ticks": 0, "gain_db": -2})
        self.assertEqual(points[-1], {"time_ticks": 20 * HOP, "gain_db": -2})
        self.assertEqual([p["time_ticks"] for p in points if p["gain_db"] == -16], [4 * HOP, 7 * HOP])
        self.assertEqual(envelope(flags, 0, 20 * HOP, -18, -14), [])

    def test_detector_threshold_is_selected_from_labeled_validation(self):
        report, threshold = calibrate(torch.tensor([-2., -.2, .4, 1.5]), torch.tensor([False, False, True, True]))
        self.assertEqual(report["f1"], 1.0)
        self.assertGreater(threshold, -.2)
        self.assertLessEqual(threshold, .4)


if __name__ == "__main__":
    unittest.main()
