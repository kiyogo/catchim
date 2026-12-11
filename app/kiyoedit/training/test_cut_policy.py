import json
from pathlib import Path
from fractions import Fraction
import tempfile
import unittest

from cut_policy import Segment, edit_action, frames_at, fps_ratio, read_labels, validate_partitions, windows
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

    def test_mixed_split_and_trim_sessions_select_the_requested_label(self):
        before = {"source_in_ticks": 16016, "duration_ticks": 120120}
        head = {**self.sample, "schema": "kiyoedit.trim/1", "operation": "trim", "event_id": "head",
                "before": before, "after": {"source_in_ticks": 44044, "duration_ticks": 92092}}
        tail = {**head, "event_id": "tail", "after": {**before, "duration_ticks": 68068}}
        extension = {**head, "event_id": "extension", "after": {**before, "duration_ticks": 200200}}
        history = [{**head, "operation": "undo"}, {**head, "operation": "redo"}]
        journal = self.log("combined", [self.sample, head, tail, extension, *history])
        self.assertEqual([sample.cut for sample in read_labels([journal])], [10])
        self.assertEqual([sample.cut for sample in read_labels([journal], "trim-start")], [7])
        self.assertEqual([sample.cut for sample in read_labels([journal], "trim-end")], [17])

    def test_trim_emits_absolute_source_frames_inside_native_off_grid_clip(self):
        fps = Fraction(30000, 1001)
        segment = Segment(self.source, fps, 20_000, 30)
        self.assertEqual(edit_action("trim-start", "clip", segment, 7, 120_120)["source"], {"start": 12, "end": 34})
        self.assertEqual(edit_action("trim-end", "clip", segment, 17, 120_120)["source"], {"start": 5, "end": 22})


class VisionTests(unittest.TestCase):
    def test_context_brackets_each_boundary_when_last_interval_is_short(self):
        sampled, left, right = boundary_pairs(6, 3)
        self.assertEqual(sampled.tolist(), [0, 3, 5])
        self.assertEqual(sampled[left].tolist(), [0, 0, 0, 3, 3])
        self.assertEqual(sampled[right].tolist(), [3, 3, 3, 5, 5])


class WindowTests(unittest.TestCase):
    def test_multiscale_windows_cover_each_candidate_once_at_fractional_fps(self):
        fps = Fraction(30000, 1001)
        start = 20020
        segment = Segment(Path("source.mp4"), fps, start, 2901)
        covered = []
        for window, first, keep in windows(segment):
            self.assertEqual(keep.step, None)
            self.assertEqual(window.start_ticks, start + ((first - keep.start - 1) * 4004))
            self.assertLessEqual(window.frames, 30 * fps)
            self.assertGreaterEqual(keep.start, 0)
            self.assertLessEqual(keep.stop, window.frames - 1)
            covered.extend(range(first, first + keep.stop - keep.start))
        self.assertEqual(covered, list(range(1, segment.frames)))


if __name__ == "__main__":
    unittest.main()
