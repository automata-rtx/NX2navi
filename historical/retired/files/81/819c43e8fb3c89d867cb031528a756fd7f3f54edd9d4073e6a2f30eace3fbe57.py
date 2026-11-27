"""Verify exact issued-module identities and static sampler access outside the runtime."""

import argparse
import ctypes
import gzip
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess
import sys

root = Path(__file__).resolve().parent
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("clang", type=Path)
parser.add_argument("modules", type=Path, nargs="?")
parser.add_argument("--log", type=Path)
args = parser.parse_args()
dll = root / "offline_sampler_reachability.dll"
subprocess.run([args.clang, "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-shared",
                root / "offline_sampler_reachability.c", "-o", dll], check=True)
checker = ctypes.CDLL(str(dll)).sampler_observed_module_uses
checker.argtypes = [ctypes.POINTER(ctypes.c_uint32), ctypes.c_uint64]
checker.restype = ctypes.c_int


def reachable(words):
    return bool(checker((ctypes.c_uint32 * len(words))(*words), len(words)))


def instructions(words):
    at = 5
    while at < len(words):
        op, count = words[at] & 0xffff, words[at] >> 16
        if not count or count > len(words) - at:
            raise ValueError("Invalid instruction span")
        yield at, op, count
        at += count


# Use the existing native pool fixture's generated module and substitute its final descriptor location.
sys.path.append(str(root.parents[2] / "tools"))
from make_pool_restore_probe import build_module

fixture = list(build_module(finite=True))
assert not reachable(fixture)
sampler = next(fixture[at + 1] for at, op, count in instructions(fixture)
               if op == 71 and count == 4 and fixture[at + 2:at + 4] == [33, 2])
for at, op, count in instructions(fixture):
    if op == 71 and count == 4 and fixture[at + 1] == sampler:
        decoration = fixture[at + 2]
        if decoration in {33, 34}:
            fixture[at + 3] = 16 if decoration == 33 else 2
assert reachable(fixture)
first_label = next(at for at, op, _ in instructions(fixture) if op == 248)
function_end = next(at for at, op, _ in instructions(fixture) if op == 56)
dead, exit_label = fixture[3], fixture[3] + 1
skipped = fixture[:first_label + 2] + [2 << 16 | 249, exit_label, 2 << 16 | 248, dead]
skipped += fixture[first_label + 2:function_end] + [2 << 16 | 248, exit_label, 1 << 16 | 253] + fixture[function_end:]
skipped[3] += 2
assert not reachable(skipped)

if not args.modules:
    print("Offline sampler proof passed final descriptor, translated descriptor and unreachable block controls")
    raise SystemExit(0)

observations = {}
for file in sorted(args.modules.glob("*.spv")):
    data = file.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    if file.stem != digest or len(data) > 256 << 10 or len(data) % 4:
        raise ValueError(f"Invalid retained final module {file.name}")
    words = struct.unpack(f"<{len(data) // 4}I", data)
    if len(words) < 5 or words[0] != 0x07230203:
        raise ValueError(f"Invalid SPIR-V header in {file.name}")
    observations[digest] = {"bytes": len(data), "direct_sample_chain": reachable(words)}
if len(observations) > 8:
    raise ValueError("Sampler diagnostic module cap exceeded")

receipts = []
if args.log:
    opener = gzip.open if args.log.suffix == ".gz" else open
    with opener(args.log, "rt", encoding="utf-8", errors="replace") as stream:
        for line in stream:
            if "resource-core sampler-pool observed " not in line:
                continue
            row = dict(re.findall(r"([a-z][a-z0-9_]*)=([^\s]+)", line))
            link = observations.get(row["module_sha256"])
            if row.get("module_dumped") == "1" and (not link or int(row["module_bytes"]) != link["bytes"]):
                raise ValueError("Issued module identity has no matching final bytes")
            row["direct_sample_chain"] = link["direct_sample_chain"] if link else None
            receipts.append(row)

print(json.dumps({"modules": observations, "issued": receipts}, indent=2))
