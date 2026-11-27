import json
from pathlib import Path
import re
import sys
from tempfile import TemporaryDirectory
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from score_player import APPLICATION, BUNDLE, DELIVERY, HEADER, MATCH, decode, hitch_report, player_score
from match_stutter import inspect_stutter


class PlayerCadence(unittest.TestCase):
    def test_same_frame_and_stutter_policy_as_archived_rich_capture(self):
        folder = MATCH / "runs/diagnostic-replay-prebuild-choice-869c073dae-01/nx-field"
        metrics = json.loads((folder / "run.json").read_bytes())["metrics"]
        log = BUNDLE["read_bytes"](folder / "game.log.gz").decode("utf-8", errors="replace")
        app, host, _ = BUNDLE["read_capture"](folder / "cadence.bin.gz")
        blocked = {int(frame): (round(float(pipe) * 1e6), round(float(xlate) * 1e6))
                   for frame, pipe, xlate in re.findall(
                       r"perf: slow frame (\d+): [\d.]+ ms; blocked pipeline ([\d.]+) xlate ([\d.]+)", log)}
        lite = [row[:3] + blocked.get(row[0], (0, 0)) + row[-2:] for row in app]
        blob = (HEADER.pack(b"NX2LIT1\0", len(lite), len(host), 0, 0)
                + b"".join(APPLICATION.pack(*row) for row in lite)
                + b"".join(DELIVERY.pack(*row) for row in host))
        self.assertEqual(decode(blob), (lite, host))
        with self.assertRaisesRegex(ValueError, "Truncated"):
            decode(blob[:-1])
        with TemporaryDirectory() as tmp:
            path = Path(tmp) / "cadence.bin"
            path.write_bytes(blob)
            skip = path.with_name("cadence.bin.skips")
            decision_blob = BUNDLE["read_bytes"](folder / "cadence.bin.skips.gz")
            skip.write_bytes(decision_blob)
            lite_log = log + f"\nplayer cadence: app={len(lite)} delivery={len(host)} overflow=0 complete=1\n"
            measured = player_score("field", lite_log, path)
            for field in ("first_present", "last_present", "route_qpc_bounds_ns", "route_wall_ns",
                          "fps_distributions", "missed_app_ids", "stress_application"):
                self.assertEqual(measured[field], metrics[field], field)
            rich_stutter = inspect_stutter("field", "nx", folder, log, metrics)
            for field in ("state", "slow_intervals", "slow_intervals_with_joined_diagnostics", "observed_count"):
                self.assertEqual(measured["diagnostics"]["compile_stutter"][field], rich_stutter[field], field)
            skip.unlink()
            with self.assertRaises(FileNotFoundError):
                player_score("field", lite_log, path)
            skip.write_bytes(decision_blob)
            with self.assertRaisesRegex(ValueError, "markers"):
                player_score("field", "marker missing\n", path)

    def test_block_is_attributed_to_interval_ending_at_its_frame(self):
        app = [(8, 1000, 0, 0, 0, 0, 0), (9, 2000, 10, 1000, 0, 0, 0),
               (10, 4000, 30, 0, 750, 0, 0), (11, 5000, 40, 0, 0, 0, 0)]
        result = hitch_report(app, [], {}, 8, 11)
        self.assertEqual(result["state"], "observed_compile_linked_hitch")
        self.assertEqual([row["app_frame"] for row in result["strongest_evidence"]], [10])

    def test_missing_application_id_fails_closed(self):
        application = [APPLICATION.pack(f, f, f, 0, 0, 0, 0) for f in (1, 3)]
        data = HEADER.pack(b"NX2LIT1\0", 2, 0, 0, 0) + b"".join(application)
        with self.assertRaisesRegex(ValueError, "continuity"):
            decode(data)


if __name__ == "__main__":
    unittest.main()
