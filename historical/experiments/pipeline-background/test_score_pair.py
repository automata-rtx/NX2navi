from pathlib import Path
import unittest

from score_pair import normalized_controls, pipelines, thread_wait_samples, wait_summary


class PairTests(unittest.TestCase):
    def test_only_the_expected_runtime_artifacts_are_normalized(self):
        folder = Path.cwd() / "archive"
        receipt = {"control_environment": {
            "NX2NAVI_INPUT_SCRIPT": r"\\.\pipe\nx2-benchmark-123-456",
            "NX2NAVI_ROUTE_CADENCE": str(folder / "cadence.bin"),
            "NX2NAVI_ROUTE_CADENCE_WAITS": str(folder / "waits.bin"),
            "NX2NAVI_LIB_PREBUILD": "512", "NX2NAVI_X": "keep",
        }}
        self.assertEqual(normalized_controls(receipt, folder, 512)[0], {"NX2NAVI_X": "keep"})
        with self.assertRaises(ValueError):
            normalized_controls(receipt, folder, 1)
        receipt["control_environment"]["NX2NAVI_ROUTE_CADENCE"] = str(folder / "different" / "cadence.bin")
        with self.assertRaises(ValueError):
            normalized_controls(receipt, folder, 512)

    def test_exact_movement_buckets_and_optional_counts(self):
        log = (
            "stage library prebuild: 512 compute pipelines, of which 512 stay\n"
            "stage library prebuild done: 512 of 512 variants in 2 ms; kept\n"
            "segment: 'movement-start' starts at frame 10, world 5\n"
            "segment: 'movement-start' frames 10-12, world 5 to 20: pipeline creates 1.2 ms (5, 0.0 MiB, longest 0.8 ms)\n"
        )
        result = pipelines(log, 10, 12)
        self.assertTrue(result["compute_terminal"]["before_movement"])
        self.assertEqual(result["cache_only_tail"], 0)
        self.assertEqual(result["create_count"], 5)
        self.assertIsNone(result["synchronous_first_dispatch_movement"])
        with self.assertRaises(ValueError):
            pipelines(log, 10, 13)

    def test_partial_thread_waits_are_not_whole_route_totals(self):
        log = "slow frame 11: 30 ms; blocked pipeline 0 xlate 1.5"
        result = thread_wait_samples(log, 10, 12)
        self.assertEqual(result["intervals_without_logged_thread_waits"], 1)
        self.assertEqual(result["pipeline_ms_observed"], 0.0)
        self.assertIsNone(thread_wait_samples(log, 20, 21)["pipeline_ms_observed"])

    def test_positive_count_without_time_is_not_zero(self):
        receipt = {"metrics": {"diagnostics": {"publication_joins": {
            "overflow": 0, "scoped_waits": {"external_wait": 4}, "scoped_wall_ns": {},
        }}}}
        values = wait_summary(receipt)["roles"]
        self.assertIsNone(values["external_wait"]["summed_ms"])
        self.assertEqual(values["descriptor_prefix"]["summed_ms"], 0.0)


if __name__ == "__main__":
    unittest.main()
