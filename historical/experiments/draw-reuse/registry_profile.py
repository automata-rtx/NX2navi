"""Attribute measured replay-owner stack samples to verified object-code ranges."""
import argparse
from collections import Counter
import json
from pathlib import Path
import re
import subprocess
import sys

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
sys.path.insert(0, str(MATCH))
from match_score import BUNDLE, sha


def code_span(obj, exe_syms, load_base):
    nm = BUNDLE["NM"]
    syms = subprocess.check_output([nm, "-n", obj],text=True,errors="replace")
    publics = [(int(a,16), n) for a,n in re.findall(r"^([0-9a-fA-F]+) T (\S+)$",syms,re.M)]
    shifts = {exe_syms[n] - offset for offset,n in publics}
    if not publics or len(shifts) != 1: raise ValueError(f"Noncontiguous or mismatched functions in {obj}")
    headers = subprocess.check_output([nm.with_name("objdump.exe"),"-h",obj]).decode()
    size = int(re.search(r"^\s*\d+ \.text\s+([0-9a-fA-F]+)\s", headers, re.M)[1],16)
    start = shifts.pop() + load_base
    return start, start + size


def report(folder, candidate, exe):
    r = json.loads((folder / "run.json").read_bytes())
    if r["exe_sha256"] != sha(exe): raise ValueError("Wrong executable")
    rsp = (candidate / "objects/link.rsp").read_text().splitlines()
    objects = {p.name:p for line in rsp if (p:=Path(line.strip('"')))}
    points,label,blob = BUNDLE["point_rows"](folder/"replay.profile.gz",exe)
    load = int(re.search(rb"(?m)^base (\w+)",blob)[1],16)
    exe_syms = {n:addr for addr,n in BUNDLE["symbols"](exe)[1].items()}
    groups = {"central_registry":"rt_resource_core_registry.o", "command_effects":"rt_resource_command_effects.o",
              "effect_intervals":"rt_resource_effects.o", "dependency_index":"rt_fresh_deps.o"}
    spans = {k:code_span(objects[v],exe_syms, load) for k,v in groups.items() if v in objects}
    assert "central_registry" in spans
    lo,hi = r["metrics"]["route_qpc_bounds_ns"]
    points = [stack for stamp,_,_,stack in points if lo <= stamp <= hi]
    inclusive,leaf,registry_leaf,registry_parent = Counter(),Counter(),Counter(),Counter()
    for stack in points:
        for group,(a,b) in spans.items():
            indices = [i for i,pc in enumerate(stack) if a <= pc < b]
            if not indices: continue
            inclusive[group] += 1
            if indices[0] == 0: leaf[group] += 1
            if group == "central_registry":
                registry_leaf[label(stack[0])] += 1
                outer = indices[-1] + 1
                registry_parent[label(stack[outer]) if outer < len(stack) else "unresolved"] += 1
    result = dict(samples=len(points),object_ranges_verified=list(spans),inclusive=dict(inclusive),leaf=dict(leaf),
                  central_registry_top_leaf=registry_leaf.most_common(12),
                  central_registry_top_caller=registry_parent.most_common(12))
    (folder/"registry-profile.json").write_text(json.dumps(result,indent=2))
    return result


if __name__ == "__main__":
    p=argparse.ArgumentParser()
    p.add_argument("folder",type=Path)
    p.add_argument("candidate",type=Path)
    p.add_argument("exe",type=Path)
    a=p.parse_args()
    print(json.dumps(report(a.folder,a.candidate,a.exe)))
