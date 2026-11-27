import argparse, difflib, hashlib, json, os, pathlib, re, shutil, subprocess
p = argparse.ArgumentParser()
p.add_argument("mode", choices=("first-use","rtt","dynamic","dynamic-owned"))
opt = p.parse_args()
root = pathlib.Path(__file__).resolve().parents[2]
work = root / "build"
drug = pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime")
frozen = pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/next-joint-alias-ledger/worktree-frozen")
if opt.mode == "first-use":
    bases = ["diagnostic-next7-current-alias-sample", "diagnostic-next7-current-alias-sample-numeric"]
    dirs = [(drug/"current-alias-sample-first-use","reviewed.patch","cfa44cd9afce26cc423245b1af0c9d489fbceb307ef7f3fb4529372b7d51059d")]
elif opt.mode in {"dynamic", "dynamic-owned"}:
    bases = ["diagnostic-next7-current-alias-sample", "diagnostic-next7-current-alias-sample-numeric",
             "diagnostic-next7-current-alias-first-use", "diagnostic-next7-current-alias-sampled-pixels"]
    dirs = [(drug/"current-alias-dynamic-on-485","reviewed.patch","00584a6c6fb17192bed61c71b2450cc24aec41a64213b915f05c70f30506682c")]
    if opt.mode == "dynamic-owned":
        bases.append("diagnostic-next7-current-alias-dynamic")
        dirs = [(drug/"current-alias-dynamic-on-485","valid-physical-image.patch","d806bbb6fc0f712f34fbf96239932f348698853fc824d4d9b2d98ed00e23634d")]
else:
    bases = ["diagnostic-next7-current-alias-regional"]
    dirs = [
        (work/"private-mfb-disjoint/alias-covers","reviewed.patch","08f932c19c239fc84061562e568e0bfffbcf45d5068dfff853fa121a3516a42a"),
        (drug/"current-alias-rtt","paired-review.patch","8f29e50bcc5aa778ddb65fa2893e783cedf7adf551cf775c3ed921c67143ea78")]
baseline = work / bases[-1]
source_specs = [json.loads((work/name/"diagnostic.json").read_text()) for name in bases]
verification = json.loads((baseline/"checkpoint-verification.json").read_text())
chain = source_specs[-1]["chain"] + [
    {"directory": baseline.name, "exe_sha256":verification["exe_sha256"], "archive_sha256":verification["archive_sha256"]}]
dest = work / ("diagnostic-next7-current-alias-" + opt.mode)
dest.mkdir(exist_ok=True)
sha = lambda data: hashlib.sha256(data).hexdigest()
norm = lambda raw: raw.replace(b"\r\n",b"\n")
actual, files, diffs, lineage = {}, {}, [], []
for i, (patch_folder, patch_file, digest) in enumerate(dirs):
    raw_patch = (patch_folder / patch_file).read_bytes()
    assert sha(raw_patch) == digest, patch_file
    authored = json.loads((patch_folder/"hashes.json").read_text())
    changes = sorted(set(re.findall(r"^\+\+\+ b/(runtime/[^\r\n]+)", raw_patch.decode(), re.M)))
    reviewed = dest / ("input-%d.patch" % i)
    reviewed.write_bytes(raw_patch)
    overlay = dest / "archive-overlay"
    env = dict(os.environ, GIT_CEILING_DIRECTORIES=str(dest))
    for name in changes:
        target=overlay/name
        target.parent.mkdir(parents=True, exist_ok=True)
        exact=next((s["files"][name] for s in reversed(source_specs) if name in s["files"]),None)
        value=pathlib.Path(exact["payload"]).read_bytes() if exact else (frozen/name).read_bytes()
        assert not exact or sha(value) == exact["result"]
        assert name not in actual
        actual[name]=value
        target.write_bytes(norm(value))
    for opt_check in (["--check"],[]):
        subprocess.run(["git","-c","core.autocrlf=false","apply","--no-index",*opt_check,str(reviewed)],cwd=overlay,env=env,check=True)
    for name in changes:
        path=overlay/name
        before=actual[name]
        after=path.read_bytes()
        owner_base=patch_folder/"base"/name
        owner_edit=patch_folder/"edit"/name
        if opt.mode == "dynamic-owned":
            assert name == "runtime/vk_exec_draw.c" and sha(before) == authored[name][1]
            assert sha(after).startswith("2783a6ed"), sha(after)
        elif owner_base.exists() and owner_edit.exists():
            a,b=authored[name] if name in authored else (authored["input"],authored["output"])
            old,new=owner_base.read_bytes(),owner_edit.read_bytes()
            assert (sha(old),sha(new)) == (a,b)
            if norm(before)!=norm(old):
                args=[dest/"merge-input-frozen",dest/"merge-input-review-before",dest/"merge-input-review-after"]
                for f, raw in zip(args,(before,old,new)): f.write_bytes(norm(raw))
                merged=subprocess.check_output(["git","merge-file","-p",*map(str,args)])
                assert norm(merged)==after
            else:
                assert after==norm(new)
        elif opt.mode=="rtt":
            exact_path=patch_folder/name
            assert exact_path.exists(),name
            assert norm(exact_path.read_bytes())==after,name
        else:
            assert name=="runtime/vk_texture.c"
            assert sha(before)=="b06e98753eb698deadcf948a1a9984f8c303a1752d69781b6d2a5d74a424f031"
            assert sha(after)=="0fe8860a706f0ce0cff89e568be78c3c3f7917a836a3b00f20fa774d9220b38c"
        if b"\r\n" in before:
            after=after.replace(b"\n",b"\r\n")
        path.write_bytes(after)
        files[name]={"original":sha(before),"result":sha(after),"payload":str(path)}
        diffs.extend(difflib.unified_diff(before.decode().splitlines(keepends=True),after.decode().splitlines(keepends=True),"a/"+name,"b/"+name))
    lineage.append({"patch":str(reviewed),"sha256":digest})
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
for name in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(baseline/name,dest/name)
run=(baseline/"run_probe.py").read_text()
recompile=set(n for n in files if n.endswith(".c"))
dependents={}
if opt.mode=="rtt":
    h="runtime/vk_exec.h"
    includes={}
    headers={x.name for x in (frozen/"runtime").glob("*.h")}
    for source in (frozen/"runtime").iterdir():
        if source.suffix in {".h",".c",".cc",".cpp"}:
            rel=source.relative_to(frozen).as_posix()
            data=(dest/"archive-overlay"/rel).read_text(encoding="utf-8") if rel in files else source.read_text(encoding="utf-8")
            includes[rel]={"runtime/"+n for n in re.findall(r'^\s*#\s*include\s*"([^"]+)"',data,re.M) if n in headers}
    rev={h}
    while True:
        more={n for n, uses in includes.items() if rev & uses}-rev
        if not more:break
        rev |= more
    compiled=set(n for n in rev if n.endswith(".c"))
    assert len(compiled)>=17 and not any(n.endswith((".cpp",".cc")) for n in rev)
    dependents={n:[h] for n in sorted(compiled-recompile)}
    recompile |= compiled
    run=run.replace("choices=(1,2,3,4,5)","choices=(1,2,6,7)")
    run=run.replace('            meta["native_checks_passed"] &= (\n                "current image alias preserved 7680 earlier bytes, applied 512 later bytes, "\n                "and matched 8192 native receiver pixels" in text)',
                    '            signature = {1: "transfer writes", 2: "transfer writes", 6: "render clears",'
                    ' 7: "render clears and 589 partial LOAD draw pixels"}[options.current_image_alias]\n'
                    '            meta["native_checks_passed"] &= (f"current image alias mode {options.current_image_alias}," in text\n'
                    '                and f"actual {signature}:" in text and "matched 8192 native receiver pixels" in text)')
(dest/"run_probe.py").write_text(run)
j={"label":"Exact archived current alias " + opt.mode,
   "chain":chain,"files":files,"recompile":sorted(recompile),"recompile_unchanged":dependents,
   "patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
(dest/"reviewed-input-provenance.json").write_text(json.dumps(lineage,indent=2)+"\n")
print(dest,j["patch_sha256"],len(recompile))

