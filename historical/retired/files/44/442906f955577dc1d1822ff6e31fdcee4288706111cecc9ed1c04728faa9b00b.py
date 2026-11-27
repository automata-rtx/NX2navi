"""Compose the verified direct delta, bound input, and target output sources on 9e89."""

from hashlib import sha256
import json
from pathlib import Path
import re
import subprocess
import tempfile


ROOT=Path(__file__).resolve().parents[1]
BUILD=ROOT.parent
BASE=BUILD/"resource-core-hybrid-player-replay-costs/inputs/runtime"
CLEAN=BUILD/"resource-core-hybrid-player-clean-stack/lane/runtime"
DIFF_BASE=BUILD/"resource-core-hybrid-player-cadence-combined/inputs/runtime"
CUSTODY=BUILD/"resource-core-hybrid-bound-input-custody/lane/runtime"
TARGET=BUILD/"resource-core-hybrid-kokiri-target-output-template/lane/runtime"
DELTA=BUILD/"resource-core-hybrid-player-continuation-delta/lane/runtime"
OUT=ROOT/"lane/runtime"
CADENCE_KEYS="CAD_TABLE_CELLS, CAD_MATERIAL_LOOKUPS, CAD_CONTINUATION_PLANS, CAD_CONTINUATION_KEPT, CAD_DESCRIPTOR_WRITES"


def read(path):
    return path.read_text()


def one(text,old,new):
    if text.count(old)!=1:raise ValueError(f"compose anchor changed: {old!r}")
    return text.replace(old,new)


def replace_scope(text, name, replacement=""):
    start=text.index(name)
    i=text.index("{",start)
    depth=1
    while depth:
        i+=1
        depth+=(text[i]=="{")-(text[i]=="}")
    return text[:start]+replacement+text[i+1:].lstrip("\n")


def merge(name, current, parent, incoming, scratch):
    if current is None or current==parent:
        return incoming
    if incoming==parent or current==incoming:
        return current
    files=[scratch/f"input-{i}" for i in range(3)]
    for path, text in zip(files,(current,parent,incoming)):
        path.write_text(text,encoding="utf-8",newline="\n")
    result=subprocess.run(["git","merge-file","-p",*map(str,files)],capture_output=True)
    if result.returncode:
        (ROOT/"offline"/f"conflict-{name}").write_bytes(result.stdout+result.stderr)
        raise ValueError(f"overlapping source changes in {name}")
    return result.stdout.decode("utf-8")


def table():
    text=read(DELTA/"texture_table_draw.inc")
    text=one(text,"    uint64_t prepare_ns;\n","")
    text=replace_scope(text,"static int named_table_work_trace(void)")
    text=replace_scope(text,"static void named_table_work_record(")
    text=one(text,"    const uint64_t prepare_start = named_table_work_trace() ? kern_now_ns() : 0;\n","")
    text=re.sub(r"(?m)^ *if \(prepare_start\) r.prepare_ns \+= kern_now_ns\(\) - prepare_start;\n","",text)
    text=one(text,"        r->material_lookups += retained != r->kinds;","        if (route_cadence_on) r->material_lookups += retained != r->kinds;")
    text=one(text,"    const uint64_t work_install_at = r->prepare_ns ? kern_now_ns() : 0;\n","")
    text=one(text,"    if (work_install_at) named_table_work_record(r, kern_now_ns() - work_install_at, PL.logn - before_writes);",
             '''    if (route_cadence_on) {
        route_cadence_add(CAD_TABLE_CELLS, r->count);
        route_cadence_add(CAD_MATERIAL_LOOKUPS, r->material_lookups);
        route_cadence_add(CAD_CONTINUATION_PLANS, r->prefix_delta && !r->full);
        route_cadence_add(CAD_CONTINUATION_KEPT, r->prefix_delta && !r->full ? r->prefix_kept : 0);
        route_cadence_add(CAD_DESCRIPTOR_WRITES, PL.logn - before_writes);
    }''')
    text=one(text,'''    if (ex->dc->table_prefix_base) {
        PL.named_prefix_full_plans += r->full;
        if (r->full) PL.named_prefix_full_cells += r->count;
        else if (r->prefix_delta) {
            PL.named_prefix_delta_plans++;
            PL.named_prefix_delta_cells += r->prefix_kept;
        }
    }
''',"")
    text=one(text,"    ROUTE_STAGE(route_plan, ROUTE_NAMED_PLAN);",
             "    CADENCE_SCOPE(cadence_plan, CAD_NAMED_PLAN_NS);\n    ROUTE_STAGE(route_plan, ROUTE_NAMED_PLAN);")
    text=one(text,"    ROUTE_STAGE(route_install, ROUTE_NAMED_INSTALL);",
             "    CADENCE_SCOPE(cadence_install, CAD_NAMED_INSTALL_NS);\n    ROUTE_STAGE(route_install, ROUTE_NAMED_INSTALL);")
    return text


def main():
    files={p.name:read(p) for p in CLEAN.iterdir() if p.is_file()}
    with tempfile.TemporaryDirectory(dir=ROOT/"offline") as folder:
        scratch=Path(folder)
        for lane, parent in ((CUSTODY,BASE),(TARGET,BASE),(DELTA,DIFF_BASE)):
            for path in sorted(lane.glob("*")):
                if path.suffix not in (".c",".h",".inc"): continue
                if path.name=="texture_table_draw.inc" and lane==DELTA:
                    files[path.name]=table()
                    continue
                key=path.name
                old=read(parent/key)
                current=files.get(key)
                if current is None:current=read(BASE/key)
                files[key]=merge(key,current,old,read(path),scratch)
    files["route_cadence.h"]=one(files["route_cadence.h"],"    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS",
                                "    "+CADENCE_KEYS+",\n    CAD_SCENE_WIDTH, CAD_SCENE_HEIGHT, CAD_COUNTERS")
    files["route_cadence.inc"]=one(one(files["route_cadence.inc"],'{"NX2CAD2",','{"NX2CAD3",'),
                                  "sizeof(RouteCadenceApp) == 176","sizeof(RouteCadenceApp) == 216")
    need_sources=("vk_exec.c","vk_exec_draw.c","texture_table_draw.inc")
    assert "NX2NAVI_NAMED_POOL_GROUPS" not in files["vk_exec.c"]
    assert "NAMED_DESCRIPTOR_SPARES" not in files["vk_exec_draw.c"]
    for name, code in files.items():
        (OUT/name).write_text(code,encoding="utf-8",newline="\n")
    (ROOT/"lane.json").write_text(json.dumps({"layout_changes":False,"files":[f"runtime/{x}" for x in sorted(files)]},indent=2)+"\n")
    receipt={name:sha256((OUT/name).read_bytes()).hexdigest() for name in sorted(files)}
    (ROOT/"offline/source-closure.json").write_text(json.dumps(receipt,indent=2)+"\n")
    print(f"Composed {len(files)} files on 9e89 without named spare/worker changes.")


if __name__=="__main__":
    main()
