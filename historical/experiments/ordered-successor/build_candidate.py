"""Build against WIP25 and rebuild every linked runtime consumer of a changed input."""
from concurrent.futures import ThreadPoolExecutor
import ctypes
import json
import os
from pathlib import Path, PurePosixPath
import re
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
BASE = MATCH / "ordered-draw"
PREV = runpy.run_path(str(BASE / "build_candidate.py"))
need, pinned, digest, link, imports, save = (PREV[n] for n in ("need","pinned","digest","link","imports","save"))
PARENT = "f65ea86a16e9b8d6907756146094c56008085a3d88bbcda93ced061b983e06ce"
RECEIPT = "c2b3a87d73c27cb0fb53b8c6789fd5e1131df2641e190dbc17c4e8f54837f1b8"
LANES = {
    "ordered-successor": {
        "vk_exec_draw.c": "441f6797d660dcd9458fbe52e3c8ae9b2f41c843fcd22dc2491c692aabf00aae",
        "vk_usnap.c": "c3ca45d4d51c3162975876e32827db60f82a2a3b1bc2bd9a3ab39ee7df4bda1e",
        "vk_mixed_uniform_snapshot.h": "1790096471dfdd60edbc0277ff02eeb4aaa7500959ad020400792453cb0c19e0",
    },
    "occlusion-reset": {"vk_exec_xfer.c": "2d25e5988180be9e675af4244469712f5f4bb41bc9d3c2bf1be681613d19a176"},
    "row-watch-default": {"texture_table_groups.inc": "64df0e3c15f804fbc3552e330107967283d68ff6b75e176d304bf892e3cc8ad6"},
    "named-record-schedule": {
        "vk_exec.c": "12bb7b55fd0a3aa89495d060fb5eea9b34583e40959c89574d6498a52a497d8e",
        "vk_named_record_schedule.h": "f493661d699dd6c309fe7ad9578e0aad8ceb096988f6aaf96afef70a53d65150",
    },
    "named-table-cost": {
        "texture_table_draw.inc": "65a880accdc02ceee849ee179460a9bafd83a7658117979fe9ca390d9783a0ed",
        "texture_table_cost.inc": "70fb31733b86c5095bbe3611b966c37ab7c59f56a22ae65a286b38729b1be8b9",
    },
}


def affected_units(paths, changed, objects):
    affected = set(changed)
    includes = {}
    for name, path in paths.items():
        if path.suffix not in (".h",".inc",".c"): continue
        local = PurePosixPath(name).parent
        relative = re.findall(r'^\s*#\s*include\s*"([^"]+)"',path.read_text(errors="replace"),re.M)
        includes[name] = {str(directory / inc) for inc in relative for directory in (local,PurePosixPath("runtime"))}
    while True:
        added = {name for name, deps in includes.items() if deps & affected} - affected
        if not added: break
        affected.update(added)
    linked = {obj.name for obj in objects}
    return sorted(name for name in affected if name.endswith(".c") and "rt_"+Path(name).stem+".o" in linked)


def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    old_parent, manifests, original, expected, _, _, _, old_objects = PREV["PREV"]["inputs"]()
    parent24_dir = PREV["BASE"]
    pinned(parent24_dir/"build.json", PREV["RECEIPT"])
    parent24 = json.loads((parent24_dir/"build.json").read_bytes())
    need((parent24["sha256"], parent24["parent"]) == (PREV["PARENT"], old_parent["sha256"]), "Wrong WIP24")
    expected.update(parent24["sources"])
    pinned(BASE/"build.json", RECEIPT)
    parent = json.loads((BASE/"build.json").read_bytes())
    need((parent["sha256"], parent["parent"]) == (PARENT, parent24["sha256"]),"Wrong parent")
    pinned(BASE/"ocarina-ordered-draw.exe", PARENT)
    parent_response = BASE/"objects/link.rsp"
    parent_vfs = BASE/"objects/overlay.json"
    pinned(parent_response,parent["response_sha256"])
    pinned(parent_vfs,parent["overlay_sha256"])
    objects = [Path(line.strip('"')) for line in parent_response.read_text().splitlines()]
    replacements = {
        "rt_"+Path(name).stem+".o": (folder, hash_)
        for folder, receipt in ((parent24_dir, parent24), (BASE, parent))
        for name, hash_ in receipt["objects"].items()
    }
    need(len(objects) == len(set(objects)) == 736, "Wrong parent object inventory")
    for old,obj in zip(old_objects,objects,strict=True):
        if obj.name in replacements:
            folder, hash_ = replacements[obj.name]
            need(obj == folder/"objects"/old.name and obj.name == old.name,"Wrong replaced object")
            pinned(obj,hash_)
        else: need(obj == old,"Wrong inherited object")
    overlay = json.loads(parent_vfs.read_bytes())
    rows = {row["name"]:row for row in overlay["roots"]}
    expected.update(parent["sources"])
    paths = {Path(name).relative_to(original).as_posix():Path(row["external-contents"]) for name,row in rows.items()}
    for name,path in paths.items(): pinned(path,expected[name])
    changes = {}
    replacements = {name: (MATCH/lane/"source/runtime"/name, sha)
                    for lane, sources in LANES.items() for name, sha in sources.items()}
    need(len(replacements) == sum(map(len, LANES.values())), "Ambiguous source override")
    for name, (path, sha) in sorted(replacements.items()):
        pinned(path, sha)
        relative = "runtime/"+path.name
        changes[relative] = sha
        need(expected.get(relative) != changes[relative],"Unchanged override: "+relative)
        virtual = (original/relative).as_posix()
        rows[virtual] = {"type":"file","name":virtual,"external-contents":path.as_posix()}
        paths[relative] = path
    units = affected_units(paths,changes,objects)
    need({"runtime/vk_exec.c", "runtime/vk_exec_draw.c", "runtime/vk_exec_xfer.c", "runtime/vk_usnap.c"} <= set(units),
         "Incomplete integrated candidate")
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec.c"][0])
    out = HERE/"objects"
    out.mkdir(exist_ok=True)
    env = dict(os.environ,PATH=str(clang.parent)+os.pathsep+os.environ["PATH"],TEMP=str(out),TMP=str(out))
    flags = manifests["flags"]["link"]
    with tempfile.TemporaryDirectory(dir=out) as d:
        check = Path(d)/"ocarina-ordered-draw-link-output.exe"
        link(flags,env,parent_response,check)
        pinned(check,PARENT)
    vfs = out/"overlay.json"
    save(vfs,dict(overlay,roots=list(rows.values())))
    def compile_one(relative):
        unit = Path(relative).name
        args = list(commands.get(unit,commands["vk_exec.c"]))
        args[-1] = str(original/relative)
        obj = out/("rt_"+Path(unit).stem+".o")
        dep = obj.with_suffix(".d")
        for flag,value in (("-o",obj),("-MF",dep),("-ivfsoverlay",vfs)): args[args.index(flag)+1] = str(value)
        subprocess.run(args,env=env,check=True)
        text = dep.read_text().replace("\\ "," ").replace("\\","/")
        return obj,{key for key in changes if (original/key).as_posix() in text}
    seen, hashes = set(), {}
    with ThreadPoolExecutor(max_workers=2) as pool:
        for unit,(obj,deps) in zip(units,pool.map(compile_one,units),strict=True):
            index, = (i for i,path in enumerate(objects) if path.name == obj.name)
            objects[index] = obj
            hashes[Path(unit).name] = digest(obj)
            seen.update(deps)
    need(seen == set(changes),"Uncompiled sources: "+str(set(changes)-seen))
    response = out/"link.rsp"
    response.write_text("\n".join(f'"{p.as_posix()}"' for p in objects)+"\n")
    pending = out/"ocarina-ordered-successor-link-output.exe"
    link(flags,env,response,pending)
    dependencies = imports(pending,clang.with_name("objdump.exe"),env)
    need(dependencies == parent["imports"],"Unexpected import difference")
    for key,hash_ in changes.items(): pinned(paths[key],hash_)
    exe = HERE/"ocarina-ordered-successor.exe"
    os.replace(pending,exe)
    staged = MATCH/"2nx2navi"/exe.name
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        temp_link = Path(tmp)/exe.name
        os.link(exe,temp_link)
        os.replace(temp_link,staged)
    need(exe.samefile(staged),"Staging failed")
    sha = digest(staged)
    save(HERE/"build.json",dict(version=(HERE/"VERSION").read_text().strip(),parent=PARENT,sha256=sha,
         parent_receipt_sha256=RECEIPT,parent_link_reproduced=True,parent_objects_count=len(objects),
         unchanged_objects=len(objects)-len(hashes),sources=changes,units=list(hashes),objects=hashes,
         imports=dependencies,overlay_sha256=digest(vfs),response_sha256=digest(response),staged_path=str(staged),
         staged_hard_link=True,game_run=False))
    print("Staged",sha,"from",len(hashes),"rebuilt units",flush=True)


if __name__ == "__main__":
    build()
