import unittest

from score_output import COUNTS, score


def row(kind, fields):
    return "submission output: " + kind + " " + " ".join(f"{key}={value}" for key, value in fields.items())


def specimen():
    inputs = [
        {"guest": 4, "window": 0, "relative": 0, "index": 0, "total_ns": 200, "probe_ns": 10,
         "invalid": 0, "issued": 1},
        {"guest": 5, "window": 0, "relative": 0, "index": 1, "total_ns": 500, "probe_ns": 20,
         "invalid": 0, "issued": 1},
    ]
    before = dict.fromkeys(COUNTS, 0) | {"guest": 4, "window": 0, "scene": 23, "capped": 0, "gap": 0}
    after = before | {
        "guest": 5, "scene": 24, "draws": 2, "owner_draws": 2, "inspected": 3, "linked": 1, "first": 2,
        "owner_bind_ns": 90, "linked_bind_ns": 45, "named_unknown": 1, "indirect_unknown": 1,
        "owner_named": 1, "owner_indirect": 1, "named_bind_ns": 25, "indirect_bind_ns": 25,
    }
    edge = {
        "guest": 5, "window": 0, "reader": 24, "reader_app": 0, "reader_index": 1, "reader_op": 84,
        "writer": 23, "writer_app": 0, "writer_index": 0, "writer_op": 21,
        "opcode": 4, "kind": 1, "path": 1, "proof": 1, "birth": 3, "first_tracked": 1, "first_closed": 0,
        "bytes": 32768, "mapping": 5, "backing": 6, "levels": 1, "layers": 1, "values": "unknown",
        "stage": 1, "set": 1, "binding": 4, "format": 37, "view_type": 2, "aspect": 1, "feedback": 0,
        "owner_bind_ns": 45,
    }
    another = edge | {"birth": 4, "writer_op": 25, "binding": 7}
    return inputs, before, after, edge, another


class OutputTest(unittest.TestCase):
    def test_real_submission_join_preserves_unknown_named_and_deduplicates_cost(self):
        inputs, before, after, edge, another = specimen()
        result = score(inputs, [row("total", before), row("edge", edge), row("edge", another), row("total", after)])
        w = result["windows"][0]
        self.assertEqual(w["submission_wall_ns"], 700)
        self.assertEqual(w["first_tracked_draw_bind_ns"], 45)
        self.assertEqual(w["registry-native-version"], 2)
        self.assertEqual(w["named_bind_ns"], 25)
        self.assertEqual(result["named_sample_indices"], "unknown")

    def test_worker_timing_is_not_added_to_owner_elapsed(self):
        inputs, before, after, edge, _ = specimen()
        after.update(draws=2, owner_draws=1, workers=1, first=1, linked_bind_ns=0)
        edge["owner_bind_ns"] = 0
        result = score(inputs, [row("total", before), row("edge", edge), row("total", after)])
        self.assertEqual(result["windows"][0]["workers"], 1)
        self.assertEqual(result["windows"][0]["first_tracked_draw_bind_ns"], 0)

    def test_scope_crossing_invalidates_edge(self):
        inputs, before, after, edge, _ = specimen()
        after["first"] = 1
        edge["writer"] = 99
        with self.assertRaisesRegex(ValueError, "crosses unobserved submit"):
            score(inputs, [row("total", before), row("edge", edge), row("total", after)])

    def test_truncation_or_inconsistent_timing_fails(self):
        inputs, before, after, edge, _ = specimen()
        with self.assertRaisesRegex(ValueError, "Truncated edge"):
            score(inputs, [row("total", before), row("edge", edge), row("total", after)])
        after["named_bind_ns"] = 100
        with self.assertRaisesRegex(ValueError, "invalid bind clocks"):
            score(inputs, [row("total", before), row("edge", edge), row("total", after)])

    def test_missing_submit_kept_in_whole_selected_wall(self):
        inputs, before, _, _, _ = specimen()
        result = score(inputs, [row("total", before), row("missing", {"guest": 5, "window": 0})])
        self.assertEqual(result["windows"][0]["submission_wall_ns"], 700)
        self.assertEqual(result["windows"][0]["unmatched_submissions"], 1)

    def test_capped_submit_keeps_wall_and_discards_unproved_output(self):
        inputs, before, after, _, _ = specimen()
        inputs[1].update(invalid=1, ops=32768, unavailable=0)
        result = score(inputs, [row("total", before), row("missing", {"guest": 5, "window": 0})])
        w = result["windows"][0]
        self.assertEqual(w["submission_wall_ns"], 700)
        self.assertEqual(w["output_submission_wall_ns"], 200)
        self.assertEqual(w["missing_command_operation_cap"], 1)
        self.assertEqual(w["invalid_input_submission_wall_ns"], 500)
        with self.assertRaisesRegex(ValueError, "Invalid submit emitted output"):
            score(inputs, [row("total", before), row("total", after)])

    def test_wider_capture_keeps_output_with_unfinished_input_hashes(self):
        inputs, before, after, a, b = specimen()
        inputs[1].update(invalid=1, issue_limits=0, command_limits=2, unavailable=0,
                         snapshot=1, captures=1, unobserved=0, source_overflow=1, source_bytes=8388600)
        observed = score(inputs, [row("total", before), row("edge", a), row("edge", b), row("total", after)])
        w = observed["windows"][0]
        self.assertEqual(w["output_submissions"], 2)
        self.assertEqual(w["output_with_incomplete_command_input"], 1)
        self.assertEqual(w["output_with_partial_cpu_input"], 1)
        self.assertEqual(w["first_tracked_draw_bind_ns"], 45)


if __name__ == "__main__":
    unittest.main()
