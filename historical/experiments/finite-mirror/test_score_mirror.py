from dataclasses import replace
from pathlib import Path
import tempfile
import unittest

from score_mirror import MIRROR_COLUMNS, MirrorWord, mirror_receipt, read_packets, summarize
from score_shadow import Plan, Sample, Stage


IDENTITY = ("a" * 64, "b" * 64, "c" * 64)
PLAN = Plan(100, 0, 0, 180, 3, 4)
MIRROR = Sample(23, 23200000, 9, 232, 100, 1, 1, 2000, 50, 0, 4, "non-host",
                (Stage(4, True, IDENTITY),), "original-named", True, (1, 0, 17, 3, 6, 1, 1), (PLAN,))
PENDING = MirrorWord(4, 21, 1, 0, 0, 1, 1, 10, 1, 3, 0)
READY = MirrorWord(4, 22, 2, 10, 1, 4, 1, 10, 1, 4, 1)


class MirrorScoring(unittest.TestCase):
    def test_producer_ready_and_later_copy_are_separate(self):
        self.assertEqual(PENDING.disposition(), "later-import-copy")
        self.assertEqual(READY.disposition(), "previous-copy-ready-on-device")
        discarded = replace(PENDING, copy_outcome=5)
        self.assertEqual(discarded.disposition(), "discarded")
        gap = MirrorWord(status=3)
        self.assertEqual(gap.disposition(), "history-gap")

    def test_inconsistent_copy_identity_cannot_join(self):
        with self.assertRaisesRegex(ValueError, "lacks an exact probed word"):
            replace(PENDING, interval=0).validate()
        with self.assertRaisesRegex(ValueError, "lacks an exact join"):
            replace(PENDING, joined=0).validate()

    def test_repeated_word_and_sampled_work_denominators(self):
        ready = replace(MIRROR, scene=10, ordinal=406, plan_ns=1000)
        unsupported = replace(MIRROR, scene=12, plan_ns=3000, outcome="unsupported-layout", refusal=())
        after = replace(ready, frame=50)
        packets = [(MIRROR, PENDING), (ready, READY), (unsupported, MirrorWord()), (after, READY)]
        baseline = {
            "first_present_exclusive": 22, "last_present_inclusive": 25,
            "movement": {"full_cadence": {"first_movement_world_us": 22600000, "last_movement_world_us": 25200000},
                         "samples": {"samples": 3, "plan_ns": 6000}},
        }
        report = summarize(packets, baseline)
        self.assertEqual(report["all_movement"]["samples"], 3)
        self.assertEqual(report["refused_selected_mirror"]["pending_resolve_ns"], 360)
        self.assertEqual(report["resolved_source_policy_unchanged"], {})
        self.assertEqual(report["later_host_sourced_copy_plan_time_share"], 1 / 3)
        repeated = report["opaque_word_identity_repeats"]
        self.assertEqual(repeated["distinct_words_seen_in_multiple_submits"], 1)
        self.assertEqual(repeated["top_repeated_words"][0]["tracked_producers"], 1)
        self.assertEqual(report["highest_refusal_costs_by_named_plan"][0]["binding"], 17)

    def test_csv_requires_original_refusal_and_receipt_counts(self):
        header = ("frame,world_us,scene,ordinal,program,calls,named_calls,plan_ns,shadow_ns,handles,outcome,failure_stage,stages,"
                  "late_selection,issued,refusal_kind,refusal_set,refusal_binding,guest_slot,backing,producer_gate,carrier,"
                  "plan_detail,next_same_pool_plan,next_crossed_plans," + ",".join(MIRROR_COLUMNS) + "\n")
        row = ("23,23200000,9,232,100,1,1,2000,50,0,non-host,4,4:1:" + ":".join(IDENTITY) +
               ",original-named,1,1,0,17,3,6,1,1,100:0:0:180:3:4,,," +
               ",".join(str(x) for x in (4, 21, 1, 0, 0, 1, 1, 10, 1, 3, 0)) + "\n")
        with tempfile.TemporaryDirectory() as directory:
            csv = Path(directory) / "sample.csv"
            csv.write_text(header + row, encoding="utf-8")
            records = read_packets(csv)
            self.assertEqual(records, [(MIRROR, PENDING)])
            self.assertEqual(mirror_receipt("finite handle shadow: mirror_probes=1 exact_joins=1\n", records),
                             {"origin_probes": 1, "exact_copy_joins": 1})
            with self.assertRaisesRegex(ValueError, "mismatches"):
                mirror_receipt("finite handle shadow: mirror_probes=1 exact_joins=0\n", records)
            csv.write_text(header + row.replace("non-host", "unordered"), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "failed device mirror"):
                read_packets(csv)


if __name__ == "__main__":
    unittest.main()
