from pathlib import Path
import runpy
import unittest

from score_output import OLD, score


BASE = runpy.run_path(str(Path(__file__).resolve().parent.parent / "submission-output/test_score_output.py"),
                      run_name="original_test_fixture")
row = BASE["row"]


class HarvestTest(unittest.TestCase):
    def specimen(self, issued=1, writer=23, selected=1):
        inputs, first, second, _, _ = BASE["specimen"]()
        inputs[1].update(invalid=1, issue_limits=0, command_limits=2, unavailable=0,
                         snapshot=1, captures=1, unobserved=0, source_overflow=1, source_bytes=8000)
        second.update(first=0, linked=0, linked_bind_ns=0)
        coverage = lambda t: row("coverage", dict(
            guest=t["guest"], window=0, set_issues=0, root_issues=selected, harvested=1, mark_ns=9,
            cpu_draws=0, snapshot_ubo_draws=0, direct_other_bind_ns=t["owner_bind_ns"] - t["named_bind_ns"],
            cpu_neither_ns=t["owner_bind_ns"] - t["named_bind_ns"], cpu_sample_ns=0, cpu_uniform_ns=0, cpu_both_ns=0))
        mark = dict(id=1, kind=2, generation=10, windows=1, issued=issued, selected=selected, selected0=selected,
                    selected1=0, first_guest=5, first_scene=24, first_op=84, sole=int(issued == 1),
                    valid=1, hits=2, identities=1, harvest_ns=9)
        member = dict(id=1, cell=20, family=0, native=8, gpu_only=1, bytes=4096,
                      producer="completed_registry" if writer else "unknown", writer_scene=writer,
                      writer_op=25 if writer else 0)
        refusal = dict(guest=5, window=0, reason=8, members=2, draws=1, bind_ns=50)
        return inputs, [row("total", first), coverage(first), row("total", second), coverage(second),
                        row("mark", mark), row("mark_member", member), row("refusal", refusal)]

    def test_positive_mark_and_corroborated_writer_remain_distinct_from_first_consumption(self):
        inputs, lines = self.specimen()
        r = score(inputs, lines)
        self.assertEqual(r["source_coverage"][0]["direct_other_bind_ns"], 65)
        self.assertEqual(r["direct_dispositions"][0]["cpu_visible_guest_range"]["overlapping_whole_draw_bind_ns"], 50)
        mark = r["gpu_mark_generations"][0]
        self.assertEqual(mark["scope"], "one_issued_draw")
        self.assertEqual(mark["first_consumer"], "unknown")
        self.assertEqual(mark["members"][0]["writer_scene"], 23)

    def test_outside_window_draw_prevents_single_attribution(self):
        inputs, lines = self.specimen(issued=3, writer=0)
        r = score(inputs, lines)
        mark = r["gpu_mark_generations"][0]
        self.assertEqual(mark["scope"], "mark_generation")
        self.assertEqual(mark["issued"] - mark["selected"], 2)

    def test_writer_cannot_jump_an_unobserved_fence(self):
        inputs, lines = self.specimen(writer=22)
        with self.assertRaisesRegex(ValueError, "crosses an unobserved scene"):
            score(inputs, lines)


if __name__ == "__main__":
    unittest.main()
