"""Build against WIP24 and rebuild every linked runtime consumer of a changed input."""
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
BASE = MATCH / "renderer-reuse"
PREV = runpy.run_path(str(BASE / "build_candidate.py"))
need, pinned, digest, link, imports, save = (PREV[n] for n in ("need","pinned","digest","link","imports","save_json"))
PARENT = "dbeec2a24e9c5c282c5701f05979120e0ca98204c166a6e50df2ea7e2e91c98f"
RECEIPT = "f5a30121498dc11bdfb5abfbf73e79cbbf40d48f6c69bc4b20a12d520c323542"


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
    prior, manifests, original, expected, _, _, _, old_objects = PREV["inputs"]()
    pinned(BASE/"build.json", RECEIPT)
    parent = json.loads((BASE/"build.json").read_bytes())
    need((parent["sha256"], parent["parent"]) == (PARENT, prior["sha256"]),"Wrong parent")
    pinned(BASE/"ocarina-renderer-reuse.exe", PARENT)
    parent_response = BASE/"objects/link.rsp"
    parent_vfs = BASE/"objects/overlay.json"
    pinned(parent_response,parent["response_sha256"])
    pinned(parent_vfs,parent["overlay_sha256"])
    objects = [Path(line.strip('"')) for line in parent_response.read_text().splitlines()]
    replacements = {"rt_"+Path(name).stem+".o":hash_ for name,hash_ in parent["objects"].items()}
    for old,obj in zip(old_objects,objects,strict=True):
        if obj.name in replacements:
            need(obj == BASE/"objects"/old.name and obj.name == old.name,"Wrong replaced object")
            pinned(obj,replacements[obj.name])
        else: need(obj == old,"Wrong inherited object")
    overlay = json.loads(parent_vfs.read_bytes())
    rows = {row["name"]:row for row in overlay["roots"]}
    expected.update(parent["sources"])
    paths = {Path(name).relative_to(original).as_posix():Path(row["external-contents"]) for name,row in rows.items()}
    for name,path in paths.items(): pinned(path,expected[name])
    src = HERE/"source/runtime"
    changes = {}
    for path in sorted(src.glob("*")):
        need(path.is_file() and path.suffix in (".c",".inc",".h"),"Unexpected input")
        relative = "runtime/"+path.name
        changes[relative] = digest(path)
        need(expected.get(relative) != changes[relative],"Unchanged override: "+relative)
        virtual = (original/relative).as_posix()
        rows[virtual] = {"type":"file","name":virtual,"external-contents":path.as_posix()}
        paths[relative] = path
    units = affected_units(paths,changes,objects)
    need({"runtime/vk_exec.c","runtime/vk_exec_draw.c","runtime/vk_bind_recipe.c","runtime/vk_texture.c"} <= set(units),"Incomplete integrated candidate")
    commands = manifests["partial"]["compile"] | manifests["flags"]["compile"]
    clang = Path(commands["vk_exec.c"][0])
    out = HERE/"objects"
    out.mkdir(exist_ok=True)
    env = dict(os.environ,PATH=str(clang.parent)+os.pathsep+os.environ["PATH"],TEMP=str(out),TMP=str(out))
    flags = manifests["flags"]["link"]
    with tempfile.TemporaryDirectory(dir=out) as d:
        check = Path(d)/"ocarina-renderer-reuse-link-output.exe"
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
    pending = out/"ocarina-ordered-draw-link-output.exe"
    link(flags,env,response,pending)
    dependencies = imports(pending,clang.with_name("objdump.exe"),env)
    need(dependencies == parent["imports"],"Unexpected import difference")
    for key,hash_ in changes.items(): pinned(paths[key],hash_)
    exe = HERE/"ocarina-ordered-draw.exe"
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
