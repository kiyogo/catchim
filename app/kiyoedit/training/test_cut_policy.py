import json
from pathlib import Path
from fractions import Fraction
import tempfile
import unittest

from cut_policy import (
    Segment, desktop_targets, edit_action, frames_at, fps_ratio, inspect_dataset, read_labels,
    validate_partitions, windows,
)
import torch

from policy_models import ASSEMBLY_DECISIONS, Decision, choose, decision_metrics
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

    def test_drop_is_an_assembly_label_while_legacy_auto_ignores_it(self):
        drop = {**self.sample, "schema": "kiyoedit.drop/1", "operation": "drop", "event_id": "removed"}
        undo = {**drop, "operation": "undo"}
        redo = {**drop, "operation": "redo"}
        log = self.log("drop", [self.sample, drop, undo, redo])
        auto, = read_labels([log], "auto")
        assembly, = read_labels([log], "assemble")
        self.assertEqual(auto.decision, Decision("split", 10))
        self.assertEqual(assembly.decision, Decision("drop", None))
        self.assertEqual(edit_action("drop", "clip", assembly.segment, None, 120_120),
                         {"type": "timeline.delete", "clip": "clip"})

    def test_trim_emits_absolute_source_frames_inside_native_off_grid_clip(self):
        fps = Fraction(30000, 1001)
        segment = Segment(self.source, fps, 20_000, 30)
        self.assertEqual(edit_action("trim-start", "clip", segment, 7, 120_120)["source"], {"start": 12, "end": 34})
        self.assertEqual(edit_action("trim-end", "clip", segment, 17, 120_120)["source"], {"start": 5, "end": 22})

    def test_auto_uses_latest_active_decision_for_the_same_observation(self):
        keep = {**self.sample, "schema": "kiyoedit.keep/1", "operation": "keep", "event_id": "keep"}
        undo = {**self.sample, "operation": "undo"}
        redo = {**self.sample, "operation": "redo"}
        kept, = read_labels([self.log("keep", [self.sample, undo, keep])], "auto")
        self.assertEqual(kept.decision, Decision("keep", None))
        redone, = read_labels([self.log("redo", [self.sample, undo, keep, redo])], "auto")
        self.assertEqual(redone.decision, Decision("split", 10))
        self.assertEqual(read_labels([self.log("legacy", [keep, self.sample])])[0].cut, 10)

    def test_dataset_preflight_checks_the_held_out_partition(self):
        train = self.log("train", [self.sample])
        second = self.root / "second.mp4"
        second.write_bytes(b"validation bytes")
        validation = self.log("valid", [{**self.sample, "project": "valid", "path": str(second)}])
        reused = self.log("test", [{**self.sample, "project": "test"}])
        with self.assertRaisesRegex(ValueError, "share media bytes"):
            inspect_dataset([train], [validation], [reused])
        third = self.root / "third.mp4"
        third.write_bytes(b"test bytes")
        test = self.log("held-out", [{**self.sample, "project": "test", "path": str(third)}])
        with self.assertRaisesRegex(ValueError, "train is missing explicit decisions for keep"):
            inspect_dataset([train], [validation], [test])

    def test_keep_cannot_be_serialized_as_an_edit(self):
        segment = Segment(self.source, Fraction(24), 0, 30)
        with self.assertRaisesRegex(ValueError, "supported action"):
            edit_action("keep", "clip", segment, None, 150_000)


class DesktopTargetsTests(unittest.TestCase):
    def test_scene_reports_skipped_targets_and_explicit_selection_is_strict(self):
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp) / "clip.mp4"
            source.touch()
            base = {"id": "main", "type": "video", "media": "media", "plain_video": True,
                    "source_in_ticks": 0, "duration_ticks": 120_000}
            timeline = {
                "tracks": [
                    {"locked": False, "clips": [
                        base, {**base, "id": "other"}, {**base, "id": "missing", "media": "offline"},
                        {**base, "id": "audio", "type": "audio"},
                    ]},
                    {"locked": True, "clips": [{**base, "id": "locked"}]},
                ],
                "selected_clips": ["other", "main"],
                "video_sources": {"media": str(source), "offline": str(source.with_name("offline.mp4"))},
            }
            fps = Fraction(24)
            targets, skipped = desktop_targets(timeline, fps, None, True)
            self.assertEqual([ident for ident, _, _ in targets], ["main", "other"])
            self.assertEqual([item["clip"] for item in skipped], ["missing", "locked"])
            targets, skipped = desktop_targets(timeline, fps, None, False)
            self.assertEqual([ident for ident, _, _ in targets], ["other", "main"])
            self.assertFalse(skipped)
            with self.assertRaisesRegex(ValueError, "locked"):
                desktop_targets(timeline, fps, ["main", "locked"], False)
            with self.assertRaisesRegex(ValueError, "only once"):
                desktop_targets(timeline, fps, ["main", "main"], False)


class DecisionTests(unittest.TestCase):
    def test_drop_has_no_frame_and_counts_as_an_edit_on_keep(self):
        actual = choose(torch.tensor([0, 0, 0, 0, 1]), torch.tensor([7, 8, 9]), ASSEMBLY_DECISIONS)
        self.assertEqual(actual, Decision("drop", None))
        metrics = decision_metrics([(Decision("drop", None), actual), (Decision("keep", None), actual)],
                                   ASSEMBLY_DECISIONS)
        self.assertEqual(metrics["correct_action_within_two_frames"], 0.5)
        self.assertEqual(metrics["false_edit_rate_on_keep"], 1)

    def test_metrics_distinguish_wrong_action_from_wrong_frame(self):
        metrics = decision_metrics([
            (Decision("keep", None), Decision("trim-end", 10)),
            (Decision("split", 10), Decision("split", 13)),
            (Decision("trim-start", 15), Decision("trim-start", 14)),
            (Decision("trim-end", 9), Decision("keep", None)),
        ])
        self.assertEqual(metrics["action_accuracy"], 0.5)
        self.assertEqual(metrics["correct_action_within_two_frames"], 0.25)
        self.assertEqual(metrics["mean_error_frames_on_correct_edits"], 2)
        self.assertEqual(metrics["always_keep_action_accuracy"], 0.25)
        self.assertEqual(metrics["false_edit_rate_on_keep"], 1)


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
