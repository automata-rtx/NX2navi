from dataclasses import replace
from pathlib import Path
import tempfile
import unittest

from score_shadow import analyze, read_samples, receipt, Plan, Sample, Stage, time_interval, wilson


MANIFEST = {("a" * 64, "b" * 64, "c" * 64): "finite", ("d" * 64, "e" * 64, "f" * 64): "fallback"}
STAGES = tuple(Stage(4, True, group) for group in MANIFEST)
WORK = ("named_plan_ns", "named_plan_calls")


def app_row(frame, world, cost=1280, calls=128):
    return (frame, frame * 100, world, *([0] * 9), cost, calls, 0, 0)


APP = [app_row(i, i * 1000000) for i in range(20, 41)]
RESOLVED = Sample(23, 23000000, 1, 200, 45, 1, 1, 10, 1, 2, -1, "resolved", STAGES[:1])


class Scoring(unittest.TestCase):
    def test_frame_join_and_retry_denominator(self):
        first = replace(RESOLVED, frame=22, world_us=23000000)
        last = replace(RESOLVED, frame=24, world_us=24000000, calls=2, named_calls=1, plan_ns=90,
                       outcome="shader-unresolved", failure_stage=4, handles=0, stages=STAGES[1:])
        before = replace(RESOLVED, frame=21)
        after = replace(RESOLVED, frame=25)
        joined = analyze([first, last, before, after], APP, WORK, 22, 25, 128, MANIFEST)
        self.assertEqual(joined["samples"]["calls"], 3)
        self.assertEqual(joined["samples"]["named_calls"], 2)
        self.assertEqual(joined["resolved"]["plan_call_share"], 1 / 3)
        self.assertEqual(joined["resolved"]["named_cut_call_share"], 1 / 2)
        self.assertEqual(joined["resolved"]["observed_plan_time_share"], 0.1)
        self.assertEqual(joined["full_cadence"]["plan_calls"], 384)
        self.assertEqual(joined["highest_sampled_cost_blocker"], "shader-unresolved")
        self.assertEqual(joined["sample_audit"]["started_outside_frame_window"], 2)
        self.assertEqual(joined["sample_audit"]["repeat_attempts_at_ordered_position"], 1)
        self.assertEqual(joined["sample_audit"]["plan_time_share_in_frames_without_samples"], 1 / 3)

    def test_resolved_requires_all_pooled_stage_identities(self):
        unresolved = Stage(0, True, STAGES[1].identity)
        report = analyze([replace(RESOLVED, stages=(unresolved, STAGES[0]))], APP, WORK, 22, 25, 128, MANIFEST)
        self.assertEqual(report["resolved"]["plan_call_share"], 0)
        self.assertEqual(report["outcomes"]["resolved-identity-disagreement"]["samples"], 1)
        self.assertEqual(report["pooled_stage_identity"]["known_unresolved"]["samples"], 1)

    def test_no_work_cannot_be_credited_outside_world_window(self):
        samples = [replace(RESOLVED, world_us=21000000)]
        report = analyze(samples, APP, WORK, 22, 25, 128, MANIFEST)
        self.assertEqual(report["samples"]["calls"], 1)
        self.assertEqual(report["resolved"]["plan_call_share"], 0)
        self.assertEqual(report["sample_audit"]["world_boundary_disagreements"], 1)

    def test_no_sample_and_degenerate_intervals(self):
        report = analyze([], APP, WORK, 22, 25, 128, MANIFEST)
        self.assertIsNone(report["resolved"]["plan_call_share"])
        self.assertIsNone(report["resolved"]["block_bootstrap_time_share_95_descriptive"])
        self.assertGreater(wilson(0, 150)[1], 0)
        self.assertIsNone(time_interval({i: [0, 100] for i in range(20)}))
        self.assertEqual(len(time_interval({i: [i, 100] for i in range(20)})), 2)

    def test_receipt_complete_truncated_and_async(self):
        marks = ("segment: 'movement-start' starts at frame 22, world 22\n"
                 "route cadence marker: movement-end frame=25 world 25\n"
                 "route cadence: overflow=0 complete=1\n"
                 "vk: replay synchronous (NX2NAVI_REPLAY_ASYNC=0)\n")
        summary = "finite handle shadow: rate=128 attempted=4 stored=4 complete=1 written=1\n"
        self.assertEqual(receipt(marks + summary, 4), (22, 25, 128, 4, 4, True))
        self.assertFalse(receipt(marks + summary.replace("stored=4 complete=1", "stored=3 complete=0"), 3)[-1])
        with self.assertRaisesRegex(ValueError, "synchronous"):
            receipt(marks.replace("ASYNC=0", "ASYNC=1") + summary, 4)
        with self.assertRaisesRegex(ValueError, "disagrees"):
            receipt(marks + summary, 3)

    def test_stress_window_checks_owning_present_clock(self):
        samples = [replace(RESOLVED, frame=24, world_us=24000000),
                   replace(RESOLVED, frame=31, world_us=31500000),
                   replace(RESOLVED, frame=32, world_us=32000000)]
        report = analyze(samples, APP, WORK, 22, 33, 128, MANIFEST, (24000000, 32000000))
        self.assertEqual(report["full_cadence"]["presents"], 8)
        self.assertEqual(report["samples"]["samples"], 2)
        self.assertEqual(report["outcomes"]["resolved"]["samples"], 1)
        self.assertEqual(report["sample_audit"]["world_boundary_disagreements"], 1)

    def test_csv_rejects_partial_identity(self):
        header = "frame,world_us,scene,ordinal,program,calls,named_calls,plan_ns,shadow_ns,handles,outcome,failure_stage,stages\n"
        row = "23,23000000,1,200,45,1,1,10,1,2,resolved,-1,4:1:"
        with tempfile.TemporaryDirectory() as directory:
            csv = Path(directory) / "capture.csv"
            csv.write_text(header + row + ":".join(STAGES[0].identity) + "\n", encoding="utf-8")
            self.assertEqual(list(read_samples(csv)), [RESOLVED])
            csv.write_text(header + row + STAGES[0].identity[0] + "\n", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "invalid stage identity"):
                list(read_samples(csv))

    def test_source_result_is_independent_of_plan_and_issue(self):
        cases = [
            replace(RESOLVED, late_selection="indirect", issued=True, plans=(Plan(10, 1, 3, 6, 10, 5),),
                    next_plan=Plan(2, 0, 0, 2, 10, 5), next_crossed_plans=3),
            replace(RESOLVED, late_selection="scope-changed", issued=False, plans=(Plan(9, 0, 0, 4, 11, 4),)),
            replace(RESOLVED, outcome="non-host", handles=0, failure_stage=4, late_selection="original-named", issued=True,
                    refusal=(1, 0, 18, 3, 6, 1, 2), plans=(Plan(2, 0, 0, 3, 12, 6),)),
        ]
        report = analyze(cases, APP, WORK, 22, 25, 128, MANIFEST)
        self.assertEqual(report["resolved"]["plan_call_share"], 2 / 3)
        self.assertEqual(report["pre_source_resolved_and_later_issued"]["samples"], 1)
        self.assertEqual(report["named_repair_observations"]["same_pool_successor_same_cut"], 1)
        self.assertEqual(report["top_source_refusal_metadata"][0]["backing"], "device-mirror")
        self.assertEqual(report["top_source_refusal_metadata"][0]["guest_slot"], 3)

    def test_extended_csv_preserves_successor_and_disputed_issue(self):
        header = ("frame,world_us,scene,ordinal,program,calls,named_calls,plan_ns,shadow_ns,handles,outcome,failure_stage,stages,"
                  "late_selection,issued,refusal_kind,refusal_set,refusal_binding,guest_slot,backing,producer_gate,carrier,"
                  "plan_detail,next_same_pool_plan,next_crossed_plans\n")
        row = "23,23000000,1,200,45,1,1,10,1,2,resolved,-1,4:1:" + ":".join(STAGES[0].identity)
        record = ",indirect,1,-1,-1,-1,-1,0,0,0,2:1:3:5:10:11,4:0:0:3:10:11,0\n"
        with tempfile.TemporaryDirectory() as directory:
            csv = Path(directory) / "capture.csv"
            csv.write_text(header + row + record, encoding="utf-8")
            item, = list(read_samples(csv))
            self.assertEqual(item.next_plan, Plan(4, 0, 0, 3, 10, 11))
            self.assertTrue(item.issued)
            csv.write_text(header + row + record.replace(",indirect,", ",scope-changed,"), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "issued draw"):
                list(read_samples(csv))


if __name__ == "__main__":
    unittest.main()
