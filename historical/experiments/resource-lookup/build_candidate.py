"""Build WIP27 against the pinned WIP26 renderer and its inherited release objects."""
from concurrent.futures import ThreadPoolExecutor
import ctypes
import json
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

HERE = Path(__file__).resolve().parent
MATCH = HERE.parent
BASE = MATCH / "ordered-successor"
PREV = runpy.run_path(str(BASE / "build_candidate.py"))
need, pinned, digest, link, imports, save, affected_units = (PREV[n] for n in
    ("need", "pinned", "digest", "link", "imports", "save", "affected_units"))
PARENT = "fcb11ef81ea4d1d11b94cd13324676bed00cae3175da3da30aea5460cdcf59cf"
RECEIPT = "00ebc8021803026c332f4fcd8ccad8eb5a7a556148aa7be60fe65253a1196944"
LANES = {
    "attachment-publication": {
        "vk_native_image_plane_memory.inc": "a6ddd34ef57d4d45c80a14d5747a5d13c7ff25f4fbd6708c3ff25008f3723381",
    },
    "backing-projection": {
        "mem_import_backing.inc": "ea1f81242d3d5bfbc14a6d67ed80be7aa7e368b338bf3016a1b3353ad7160521",
    },
    "named-custody": {
        "texture_table_draw.inc": "7e862784fe45ba28d2942a277e071d77994e7e48a0ab78b65cecca2ff67e3712",
        "texture_table_direct.h": "4b7603da6c0e7b8cfa854de0397f8b99edc8a2c6cd06d9f17ded8b53a0018b59",
    },
    "registry-overlap": {
        "resource_core_registry.c": "f63a0356a49051260a71ecd0a14fbc11f89c1b8a74599c45dccd4b2637363f4d",
    },
}

def build():
    ctypes.windll.kernel32.SetErrorMode(0x8003)
    wip25 = PREV["PREV"]
    old_parent, manifests, original, expected, _, _, _, old_objects = wip25["PREV"]["inputs"]()
    replacements = {}
    previous_digest = old_parent["sha256"]
    for folder, binary_sha, receipt_sha in ((wip25["BASE"], wip25["PARENT"], wip25["RECEIPT"]),
                                             (PREV["BASE"], PREV["PARENT"], PREV["RECEIPT"]),
                                             (BASE, PARENT, RECEIPT)):
        pinned(folder/"build.json", receipt_sha)
        parent = json.loads((folder/"build.json").read_bytes())
        need((parent["sha256"], parent["parent"]) == (binary_sha, previous_digest), "Wrong parent lineage")
        previous_digest = binary_sha
        expected.update(parent["sources"])
        replacements.update({"rt_"+Path(name).stem+".o": (folder, sha) for name, sha in parent["objects"].items()})
    pinned(BASE/"ocarina-ordered-successor.exe", PARENT)
    parent_response = BASE/"objects/link.rsp"
    parent_vfs = BASE/"objects/overlay.json"
    pinned(parent_response,parent["response_sha256"])
    pinned(parent_vfs,parent["overlay_sha256"])
    objects = [Path(line.strip('"')) for line in parent_response.read_text().splitlines()]
    need(len(objects) == len(set(objects)) == 736, "Wrong parent object inventory")
    for old,obj in zip(old_objects,objects,strict=True):
        if obj.name in replacements:
            folder, hash_ = replacements[obj.name]
            need(obj == folder/"objects"/old.name and obj.name == old.name,"Wrong replaced object")
            pinned(obj,hash_)
        else: need(obj == old,"Wrong inherited object")
    overlay = json.loads(parent_vfs.read_bytes())
    rows = {row["name"]:row for row in overlay["roots"]}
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
    need({"runtime/memory.c", "runtime/resource_core_registry.c", "runtime/vk_exec_draw.c", "runtime/vk_memory.c"} <= set(units),
         "Incomplete integrated candidate")
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec.c"][0])
    out = HERE/"objects"
    out.mkdir(exist_ok=True)
    env = dict(os.environ,PATH=str(clang.parent)+os.pathsep+os.environ["PATH"],TEMP=str(out),TMP=str(out))
    flags = manifests["flags"]["link"]
    with tempfile.TemporaryDirectory(dir=out) as d:
        check = Path(d)/"ocarina-ordered-successor-link-output.exe"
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
    pending = out/"ocarina-resource-lookup-link-output.exe"
    link(flags,env,response,pending)
    dependencies = imports(pending,clang.with_name("objdump.exe"),env)
    need(dependencies == parent["imports"],"Unexpected import difference")
    for key,hash_ in changes.items(): pinned(paths[key],hash_)
    exe = HERE/"ocarina-resource-lookup.exe"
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
