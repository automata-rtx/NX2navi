"""Headless round-trip of the C recorder and Python reader, including fast exit."""

import os
import json
from pathlib import Path
import subprocess
import tempfile
import unittest

from read_paired_guest import Trace, STAGES


HERE = Path(__file__).resolve().parent
MANIFEST = HERE.parents[3] / ".worktrees/resource-path/build/resource-core-hybrid-player-fourfold-production/input-manifest.json"


class PairedProbeTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(dir=HERE, prefix="probe-test-")
        cls.addClassCleanup(cls.temp.cleanup)
        cls.exe = Path(cls.temp.name) / "test_paired_guest.exe"
        compiler = Path(json.loads(MANIFEST.read_text())["compile"]["vk_exec.c"][0])
        cls.env = dict(os.environ, PATH=str(compiler.parent) + os.pathsep + os.environ["PATH"])
        cls.env.update(TEMP=cls.temp.name, TMP=cls.temp.name)
        subprocess.run(
            [str(compiler), "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror",
             str(HERE / "test_paired_guest.c"), "-o", str(cls.exe)], check=True,
            env=cls.env,
        )

    def record(self, mode=0, **env_overrides):
        path = Path(self.temp.name) / f"trace-{mode}.bin"
        env = {k: v for k, v in self.env.items() if not k.startswith("NX2NAVI_PAIRED_GUEST_")}
        env.update(NX2NAVI_PAIRED_GUEST_TRACE=str(path))
        env.update(env_overrides)
        subprocess.run([str(self.exe), str(mode)], env=env, check=True)
        return path

    def test_roundtrip(self):
        path = self.record()
        with Trace(path) as trace:
            trace.verify()
            a, b = trace.submissions()
            one, = trace.draws(a)
            two, = trace.draws(b)
            self.assertEqual((a.seq, a.frame, a.world_us), (10, 111, 10000000))
            self.assertEqual((b.seq, b.frame, b.world_us), (12, 130, 10250000))
            self.assertEqual((a.original_ops, one.original_ordinal), (2, 2))
            self.assertNotEqual(a.opcode_hash, b.opcode_hash)
            self.assertEqual((one.shape, one.shader, one.pass_id), (two.shape, 33, 44))
            self.assertEqual((one.executions, one.retries, one.issues, one.conflicts),
                             ((0, 1, 0, 0), (0, 1, 0, 0), (0, 5, 1, 0), 2))
            self.assertEqual(one.owner_ns[STAGES.index("declare")], 20)
            self.assertEqual(one.worker_ns[STAGES.index("draw_state")], 20)
            self.assertEqual((one.binding_identity, one.binding_flags, one.binding_conflicts), (1234, 21, 1))
            self.assertEqual(b.owner_ns[STAGES.index("worker_join")], 20)
            x, y, z = trace.boundaries()
            self.assertEqual((x.draw, x.seq, y.ns, z.ns), (1, 10, 741, 913))

    def test_capacity_and_invalid_policy_are_rejected(self):
        with self.assertRaisesRegex(ValueError, "draw capacity"):
            Trace(self.record(1))
        with self.assertRaisesRegex(ValueError, "invalid capture configuration"):
            Trace(self.record(2, NX2NAVI_PAIRED_GUEST_BEGIN_US="invalid"))

    def test_truncation_is_rejected(self):
        path = self.record()
        with path.open("r+b") as file:
            file.truncate(path.stat().st_size - 1)
        with self.assertRaisesRegex(ValueError, "size does not match"):
            Trace(path)


if __name__ == "__main__":
    unittest.main()
