"""Check retry and runner routing without launching a game or generating timings."""

from pathlib import Path
from tempfile import TemporaryDirectory
from unittest import TestCase, main
from unittest.mock import patch

import bench_formal as bench
import match_run


class FormalRetry(TestCase):
    def test_retries_and_resumes_without_overwriting(self):
        outcomes = {"kokiri": {1: "excluded_compile_stutter", 2: "review_pending"},
                    "field": {1: "qualified", 2: "qualified", 3: "visual_rejected"}}
        launched = []

        def launch(scene, index):
            self.assertNotIn(index, outcomes[scene])
            launched.append((scene, index))
            if (scene, index) == ("kokiri", 3):
                return "unresolved_compile_attribution"
            return "review_pending"

        bench.fill_scores(outcomes, launch)
        self.assertEqual(launched, [("kokiri", 3), ("field", 4), ("kokiri", 4), ("kokiri", 5)])
        outcomes["kokiri"][4] = "visual_rejected"
        bench.fill_scores(outcomes, launch)
        self.assertEqual(launched[-1], ("kokiri", 6))
        self.assertEqual(outcomes["kokiri"][1], "excluded_compile_stutter")

    def test_cap(self):
        got = bench.fill_scores({"field": {}}, lambda *_: "excluded_compile_stutter")
        self.assertEqual(list(got["field"]), list(range(1, bench.MAX_SCORES + 1)))

    def test_exclusion_preserves_and_checks_archives(self):
        row = dict(status="excluded_compile_stutter", errors=["material synchronous wait"],
                   details={"compilation_stutter": {"state": "observed_compile_linked_hitch", "observed_count": 1}})
        with TemporaryDirectory(dir=bench.HERE) as tmp, patch.object(bench, "RUNS", Path(tmp)):
            folder = bench.route_folder("scored", "field", 1)

            def archive(*args, **kwargs):
                folder.mkdir(parents=True)
                bench.write_new(folder / "run.json", {"desktop": {"visible_at": "2026-11-27T00:00:00+00:00"}})
                for name in bench.ARCHIVES[1:]:
                    (folder / name).write_bytes(name.encode())

            with patch.object(bench, "run", side_effect=archive), patch.object(bench, "watch_attempt"), \
                    patch.object(bench, "validate_run", return_value=row), patch.object(bench, "warmups_before"):
                got = bench.run_attempt("scored", "field", 1, {}, bench.SUCCESSOR.exe)
            self.assertEqual(got, "excluded_compile_stutter")
            self.assertEqual(bench.score_states("field"), {1: got})
            self.assertEqual(bench.exclusion_record(folder)["evidence"], row["details"]["compilation_stutter"])
            self.assertTrue(all((folder / name).is_file() for name in bench.ARCHIVES))
            (folder / "game.log.gz").write_bytes(b"replaced")
            with self.assertRaisesRegex(ValueError, "Formal archive was replaced"):
                bench.score_states("field")

    def test_previous_labels_and_both_runner_selectors(self):
        class RunnerVerified(Exception):
            pass

        for candidate in (bench.SUCCESSOR, bench.Candidate("wip27", "resource-lookup", "f" * 64)):
            for kind, index in (("warm", 1), ("scored", 3), ("scored", 8)):
                folder = bench.route_folder(kind, "field", index, candidate)
                label = f"{kind}-{candidate.tag}-{candidate.digest[:10]}-{index:02d}"
                self.assertEqual(folder.parent.name, label)
                with patch.object(match_run, "verify_runtime", side_effect=RunnerVerified) as verify:
                    with self.assertRaises(RunnerVerified):
                        match_run.run("field", "nx", label, **candidate.selector(), field_prebuild=True,
                                      finish_prebuild=True, **{f"formal_{candidate.tag}": True})
                    self.assertTrue(all(verify.call_args.kwargs[key] for key in candidate.selector()))
            for label in (f"warm-{candidate.tag}-{candidate.digest[:10]}-04",
                          f"scored-{candidate.tag}-{candidate.digest[:10]}-09"):
                with patch.object(match_run, "verify_runtime", side_effect=RunnerVerified):
                    with self.assertRaisesRegex(ValueError, "Expected formal"):
                        match_run.run("field", "nx", label, **candidate.selector(), field_prebuild=True,
                                      finish_prebuild=True, **{f"formal_{candidate.tag}": True})


if __name__ == "__main__":
    main()
