import runpy
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest


HERE = Path(__file__).resolve().parent
SCORE = runpy.run_path(str(HERE.parents[1] / "submission-fixture/score_inputs.py"))


def specimen():
    return dict(app=101, guest=332, window=0, relative=0, index=0, queue=1, queue_flags=9, world_us=10_022_000,
                invalid=0, ops=40002, shape="a" * 16, commands="b" * 16, unavailable=0, draws=3200,
                producers=40, reports=2100, conditions=1020, events=21, snapshot=1, captures=1, captured=3000,
                unobserved=0, source_bytes=3_200_000, source_digest="c" * 32, source_overflow=0, issued=1,
                total_ns=72_000_000, probe_ns=3_000_000, issue_limits=0, command_limits=0, handles=17,
                command_bytes=3_800_000, command_scanned_bytes=3_800_000, source_eligible_bytes=3_200_000)


class Bounds(unittest.TestCase):
    def test_issue_stays_usable_with_partial_hashes(self):
        v = specimen()
        v.update(invalid=1, command_limits=2, command_bytes=20_000_000, source_overflow=1,
                 source_eligible_bytes=9_000_000)
        with TemporaryDirectory(dir=HERE) as folder:
            path = Path(folder) / "row.log"
            path.write_text("submission fixture: row " + " ".join(f"{k}={value}" for k, value in v.items()) +
                            "\nsubmission fixture: end window=0 count=1 cutoff=0 last_app=102 next=1 configured=1\n",
                            encoding="utf-8")
            observed = SCORE["observe"](path)
            self.assertTrue(SCORE["output_eligible"](observed[0]))
            summary = SCORE["partial"](observed)[0]
            self.assertEqual(summary["reasons"], {"command_byte_cap": 1, "source_byte_cap": 1})
            self.assertEqual(summary["cpu_eligible_bytes"], 9_000_000)
            self.assertEqual(summary["bytes_hashed"], 3_200_000)
            self.assertEqual(summary["output_eligible_submissions"], 1)
            with self.assertRaisesRegex(ValueError, "command_byte_cap"):
                SCORE["read"](path)

    def test_real_issuer_failure_refuses_outputs_even_if_hash_complete(self):
        v = specimen()
        v.update(invalid=1, issue_limits=5)
        self.assertFalse(SCORE["output_eligible"](v))
        self.assertEqual(SCORE["issue_reasons"](v), ["submit_or_present_overlap", "app_epoch_changed"])
        self.assertEqual(SCORE["command_reasons"](v), [])


if __name__ == "__main__":
    unittest.main()
