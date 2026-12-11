import json
from pathlib import Path
import tempfile
import unittest

import torch

from cut_policy import ORDER_SCHEMA, read_labels
from sequence_policy import best_order, read_orders, summarize


class SequenceTests(unittest.TestCase):
    def test_search_finds_global_order_instead_of_largest_individual_edge(self):
        scores = torch.tensor([
            [0, 9, 10, -10],
            [-10, 0, 8, -10],
            [-10, -10, 0, 7],
            [1, -10, -10, 0],
        ])
        self.assertEqual(best_order(scores), (0, 1, 2, 3))
        self.assertEqual(best_order(torch.zeros(4, 4)), (0, 1, 2, 3))
        self.assertEqual(summarize([(0, 1, 3, 2)])["correct_edges"], 1)

    def test_uses_latest_approved_order_and_coexists_with_cut_labels(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            path = root / "recording.jsonl"
            one = {"clip": "a", "path": str(root / "a.mp4"), "source_in_ticks": 0, "duration_ticks": 120000}
            two = {**one, "clip": "b", "path": str(root / "b.mp4")}
            metadata = {"project": "project", "scene": "scene", "fps": {"numerator": 24, "denominator": 1}}
            cut = {**one, **metadata, "schema": "kiyoedit.split/1", "operation": "split",
                   "event_id": "split", "cut_offset_ticks": 40000}
            order = {**metadata, "schema": ORDER_SCHEMA, "operation": "order", "event_id": "first",
                     "clips": [one, two]}
            revised = {**order, "event_id": "second", "clips": [two, one]}
            records = [cut, order, revised]
            path.write_text("".join(json.dumps(row) + "\n" for row in records), encoding="utf-8")
            sample, = read_orders([path])
            self.assertEqual([segment.path.name for segment in sample.segments], ["b.mp4", "a.mp4"])
            example, = read_labels([path])
            self.assertEqual(example.cut, 8)
            records[-1] = {**revised, "clips": [one, one]}
            path.write_text("".join(json.dumps(row) + "\n" for row in records), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "unique"):
                read_orders([path])


if __name__ == "__main__":
    unittest.main()
