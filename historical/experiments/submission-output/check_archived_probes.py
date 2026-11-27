"""Verify existing Vulkan correctness receipts without launching their binaries."""

from hashlib import sha256
import json
from pathlib import Path
import re


ROOT = Path(__file__).resolve().parents[3] / ".worktrees" / "resource-path" / "build"
CASES = (
    ("next-joint-native-harness", "ordered-t2t", "PROBE_ORDERED_T2T",
     r"checked 2048 pixels\b", "ordered T2T"),
    ("next-joint-native-harness", "pooled-dispatch", "PROBE_POOL_DISPATCH",
     r"wrote 32 exact RGBA values through one native set publication\b", "ordered pooled compute"),
    ("next-joint-storage-gpa", "storage-write-plan", "PROBE_STORAGE_WRITE_PLAN",
     r"installed 2 private images, used 1 sampled aliases and checked 10240 prior/current pixels\b",
     "ordered storage write plan"),
)


def check():
    for directory, case, knob, witness, name in CASES:
        root = ROOT / directory
        receipt = json.loads((root / f"probe-run-{case}-without-ngx.json").read_bytes())
        log = (root / f"probe-vkexec-{case}-without-ngx.log").read_bytes()
        if receipt["log_sha256"] != sha256(log).hexdigest():
            raise ValueError(f"{case}: archived log hash changed")
        if receipt["exit_code"] != 0 or not receipt["native_checks_passed"]:
            raise ValueError(f"{case}: unsuccessful Vulkan fixture")
        text = log.decode("utf-8", errors="replace")
        if (receipt["settings"].get(knob) != "1" or not re.search(witness, text) or
                f"probe-vkexec: {name} passed (0 validation errors)" not in text):
            raise ValueError(f"{case}: expected output or path witness missing")
        print(f"{case}: existing exact outputs verified, {receipt['executable_sha256'][:12]}"
              f", validation layer available={not receipt['validation_layer_unavailable']}")


if __name__ == "__main__":
    check()
