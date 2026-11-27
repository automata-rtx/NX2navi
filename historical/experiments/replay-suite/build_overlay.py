"""Rebuild only affected C translation units against the measured writer-growth baseline."""
from concurrent.futures import ThreadPoolExecutor
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

OUT = Path(__file__).resolve().parent
MATCH = OUT.parent
BASE = MATCH/"writer-growth"
PROJECT = MATCH.parents[1]
LANES = PROJECT/".worktrees/resource-path/build"
PRIMARY = json.loads((LANES/"resource-core-hybrid-player-partial-prefix/input-manifest.json").read_bytes())
FLAGS = json.loads((LANES/"resource-core-hybrid-player-fourfold-production/input-manifest.json").read_bytes())
ORIGINAL = Path(FLAGS["compile"]["vk_exec_draw.c"][-1]).parents[1]
PIN = "f295e2c65873af352b7e33d803021ac15d95fb5fde9bc0573658f29de8697ea7"


def sha(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f,"sha256").hexdigest()


def build(control, units):
    assert sha(BASE/"ocarina-writer-growth.exe")==PIN
    expected=dict(PRIMARY["effective_source_inputs"])
    expected["runtime/resource_core_registry.c"]=json.loads((BASE/"candidate.json").read_bytes())["registry_source_new_sha256"]
    files={}
    for name,digest in expected.items():
        if not name.startswith("runtime/"):
            continue
        for root in (BASE/"source",LANES/"resource-core-hybrid-player-fourfold-production/baseline-43768105",ORIGINAL):
            src=root/name
            if src.is_file() and sha(src)==digest:
                files[name]=src
                break
        else:
            raise RuntimeError("Missing verified source: "+name)
    changes={}
    if not control:
        for src in (OUT/"source/runtime").rglob("*"):
            if src.is_file():
                name=src.relative_to(OUT/"source").as_posix()
                if name not in files or sha(src)!=sha(files[name]):
                    changes[name]=sha(src)
                    files[name]=src
        assert changes, "No modifications"
    dest=OUT/("control-objects" if control else "objects")
    dest.mkdir(exist_ok=True)
    overlay=dest/"overlay.json"
    overlay.write_text(json.dumps({"version":0,"use-external-names":False,"case-sensitive":False,"roots":[
        {"type":"file","name":(ORIGINAL/name).as_posix(),"external-contents":src.as_posix()} for name,src in files.items()]}))
    objects=[Path(row.strip('"')) for row in (BASE/"link.rsp").read_text().splitlines() if row.strip()]
    original_objects=list(objects)
    assert len(objects)==736 and objects[725]==BASE/"registry-growth.o"
    clang=Path(FLAGS["compile"]["vk_exec_draw.c"][0])
    env=os.environ.copy()
    env["PATH"]=str(clang.parent)+os.pathsep+env["PATH"]
    def compile_one(unit):
        command=PRIMARY["compile"].get(unit) or FLAGS["compile"].get(unit)
        args=list(command or FLAGS["compile"]["vk_exec.c"])
        if not command:
            args[-1]=str(ORIGINAL/"runtime"/unit)
        name="rt_"+Path(unit).stem+".o"
        i=725 if unit=="resource_core_registry.c" else next(i for i,p in enumerate(objects) if p.name==name)
        target=dest/name
        for key,value in (("-ivfsoverlay",overlay),("-MF",target.with_suffix(".d")),("-o",target)):
            args[args.index(key)+1]=str(value)
        subprocess.run(args,env=env,check=True)
        return i,target
    with ThreadPoolExecutor(max_workers=3) as pool:
        for i,obj in pool.map(compile_one, units):
            objects[i]=obj
    if control:
        def text_section(obj):
            output=dest/(obj.stem+".section")
            subprocess.run([str(clang.with_name("objcopy.exe")),"-O","binary","--only-section=.text",obj,output],env=env,check=True)
            digest=sha(output)
            output.unlink()
            return digest
        for obj,old in zip(objects,original_objects):
            if obj!=old:
                if text_section(obj)!=text_section(old):
                    raise RuntimeError("Baseline machine code differs: "+obj.name)
                print("Matched baseline machine code:",obj.name)
        return
    rsp=dest/"link.rsp"
    rsp.write_text("\n".join('"'+p.as_posix()+'"' for p in objects)+"\n")
    exe=OUT/"ocarina-replay-candidate.exe"
    temporary=OUT/"replay-link-output.exe"
    link=list(FLAGS["link"])
    link=[a for a in link if not a.startswith("-Wl,-Map,") and a!="-Wl,--trace"]
    link[link.index("-o")+1]=str(temporary)
    link[next(i for i,a in enumerate(link) if a.startswith("@"))]="@"+str(rsp)
    subprocess.run(link,env=env,check=True)
    os.replace(temporary,exe)
    result=dict(version=(OUT/"VERSION").read_text().strip(), parent=PIN,
                previous_benchmark="bc62272a1578e2855a2ef0c02970ae906df026fe366bb995951a82c8aad5466b",
                sha256=sha(exe),sources=changes,units=units,unchanged_objects=736-len(units))
    previous=OUT/"build.json"
    if previous.exists():
        old=json.loads(previous.read_bytes())
        (OUT/("build-"+old["sha256"][:10]+".json")).write_text(json.dumps(old,indent=2))
    (OUT/"build.json").write_text(json.dumps(result,indent=2))
    print(json.dumps(result))


if __name__=="__main__":
    p=argparse.ArgumentParser()
    p.add_argument("--control",action="store_true")
    p.add_argument("units",nargs="+")
    options=p.parse_args()
    build(options.control,options.units)
