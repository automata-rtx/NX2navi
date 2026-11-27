import unittest

from score_pair import recording


def report(frame, largest=10):
    return (f"named recording: frame={frame} candidates=90 worker_draws=30 indirect_draws=3 runs=5 segments=8 "
            f"interrupted=4 unavailable=0 no_room=0 worker_ns=10000 owner_ns=0 join_ns=1000 largest_segment_ns={largest}\n")


class RecordingTests(unittest.TestCase):
    def test_uses_complete_intervals_and_retains_the_largest_segment(self):
        log = report(60) + report(120) + report(180, 30) + report(240, 80)
        result = recording(log, 61, 240, enabled=True)
        self.assertEqual(result["scoped_window_frames"], [120, 240])
        self.assertEqual(result["totals"]["candidates"], 180)
        self.assertEqual(result["totals"]["largest_segment_ns"], 80)

    def test_serial_arm_must_have_no_tape_receipts(self):
        with self.assertRaises(ValueError):
            recording(report(60), 120, 240, enabled=False)
        self.assertIsNone(recording("", 120, 240, enabled=False)["scoped_window_frames"])

    def test_repeated_and_partial_windows_cannot_score(self):
        for log in (report(120), report(120) + report(120), report(120).replace("segments=8", "segments=4")):
            with self.assertRaises(ValueError):
                recording(log, 120, 240, enabled=True)


if __name__ == "__main__":
    unittest.main()
