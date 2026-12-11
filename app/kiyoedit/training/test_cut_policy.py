import json
from pathlib import Path
import tempfile
import unittest

from cut_policy import frames_at, fps_ratio, read_labels, validate_partitions
from vision import boundary_pairs


class DatasetTests(unittest.TestCase):
    def setUp(self):
        workspace = tempfile.TemporaryDirectory()
        self.addCleanup(workspace.cleanup)
        self.root = Path(workspace.name)
        self.source = self.root / "footage.mp4"
        self.source.write_bytes(b"source bytes")
        self.sample = {
            "schema": "kiyoedit.split/1", "operation": "split", "event_id": "project/clip/cut",
            "project": "project", "path": str(self.source),
            "fps": {"numerator": 30000, "denominator": 1001},
            "source_in_ticks": 16016, "duration_ticks": 120120, "cut_offset_ticks": 40040,
        }

    def log(self, name, events):
        path = self.root / name
        path.write_text("".join(json.dumps(event) + "\n" for event in events), encoding="utf-8")
        return path

    def test_native_fractional_timebase_and_undo_redo(self):
        undo = {**self.sample, "operation": "undo"}
        redo = {**self.sample, "operation": "redo"}
        with self.assertRaisesRegex(ValueError, "No active"):
            read_labels([self.log("undone", [self.sample, undo])])
        example, = read_labels([self.log("redone", [self.sample, undo, redo])])
        self.assertEqual(example.cut, 10)
        self.assertEqual(example.segment.frames, 30)
        self.assertEqual(example.segment.start_ticks, 16016)
        self.assertEqual(frames_at(40040, fps_ratio(30000, 1001)), 10)

    def test_reject_history_that_does_not_describe_a_valid_undo(self):
        with self.assertRaisesRegex(ValueError, "Invalid undo"):
            read_labels([self.log("broken", [{**self.sample, "operation": "undo"}])])

    def test_reject_leakage_by_project_and_media_even_if_renamed(self):
        train = read_labels([self.log("train", [self.sample])])
        with self.assertRaisesRegex(ValueError, "share a project"):
            validate_partitions(train, train)
        other = self.root / "renamed.mp4"
        other.write_bytes(self.source.read_bytes())
        valid = read_labels([self.log("valid", [{**self.sample, "project": "valid", "path": str(other)}])])
        with self.assertRaisesRegex(ValueError, "share media bytes"):
            validate_partitions(train, valid)
        other.write_bytes(b"different bytes")
        validate_partitions(train, valid)


class VisionTests(unittest.TestCase):
    def test_context_brackets_each_boundary_when_last_interval_is_short(self):
        sampled, left, right = boundary_pairs(6, 3)
        self.assertEqual(sampled.tolist(), [0, 3, 5])
        self.assertEqual(sampled[left].tolist(), [0, 0, 0, 3, 3])
        self.assertEqual(sampled[right].tolist(), [3, 3, 3, 5, 5])


if __name__ == "__main__":
    unittest.main()
