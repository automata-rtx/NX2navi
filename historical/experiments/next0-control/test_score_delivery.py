from pathlib import Path
import tempfile
import unittest

from score_delivery import delivery_rows, marker_bounds, score


class CommonDeliveryTest(unittest.TestCase):
    def test_slow_interval_includes_missing_and_failed_application_presents(self):
        app = [(i, 10_000_000, 4_000_000 + i * 100_000) for i in range(1, 6)]
        delivery = [(1, 1, 2, 10_000_000, 1), (3, 2, 3, 30_000_000, 0), (5, 3, 4, 50_000_000, 1)]
        result = score(app, delivery, 1, 5, "kokiri")
        self.assertEqual(result["successful_host_call"]["average_fps"], 25)
        self.assertEqual(result["missing_host_ids"], [2, 4])
        self.assertEqual(result["failed_host_ids"], [3])
        self.assertFalse(result["stress_world_bounds_complete_in_movement"])

    def test_truncated_or_unsuccessful_endpoint_is_not_a_route_score(self):
        app = [(i, 10_000_000, 5_000_000) for i in range(1, 4)]
        native = [(1, 1, 2, 10_000_000, 1), (2, 2, 3, 20_000_000, 1)]
        with self.assertRaisesRegex(ValueError, "not flushed"):
            score(app, native, 1, 3, "field")
        with self.assertRaisesRegex(ValueError, "lack successful"):
            score(app, native + [(3, 3, 4, 30_000_000, 0)], 1, 3, "field")

    def test_shifted_duplicate_and_misordered_receipt_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "delivery.tsv"
            path.write_text("frame\tqueued_ns\tflip_start_ns\tflip_end_ns\tshown\n"
                            "4\t3\t4\t5\t1\n4\t4\t5\t6\t1\n")
            with self.assertRaisesRegex(ValueError, "Duplicate"):
                delivery_rows(path)
        log = ("[host] segment: 'movement-start' starts at frame 1, world 5.0 s\n"
               "[host] segment: 'movement-end' starts at frame 5, world 20.0 s\n")
        self.assertEqual(marker_bounds(log), ((1, 5.0), (5, 20.0)))
        with self.assertRaisesRegex(ValueError, "Conflicting"):
            marker_bounds(log + log.replace("frame 5", "frame 6"))


if __name__ == "__main__":
    unittest.main()
