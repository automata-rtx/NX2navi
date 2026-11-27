import difflib, hashlib, json, os, pathlib, re, shutil, subprocess
root=pathlib.Path.cwd().resolve()
base=root/"build/next-joint-foundation-native"
frozen=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/base.name/"worktree-frozen"
dest=root/"build/diagnostic-next7-current-alias-target-load"
dest.mkdir(exist_ok=True)
check=json.loads((base/"checkpoint-verification.json").read_text())
capture=json.loads((base/"live-capture.json").read_text())
sha=lambda b: hashlib.sha256(b).hexdigest()
norm=lambda b:b.replace(b"\r\n",b"\n")
patches=[
(root/"build/private-mfb-disjoint/alias-discovery","reviewed.patch","9470a30a200656a154279cca8b589cd0846e2300681b0f996d56df4a72cb8287"),
(pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime/current-alias-target-load"),
 "paired-review.patch","61af923f047bdf2904c790b97af480f1f8047fb4d3abaaec77b1fc216d698bcc")]
original, files, diffs, provenance={}, {}, [], []
overlay=dest/"archive-overlay"
env=dict(os.environ,GIT_CEILING_DIRECTORIES=str(dest))
def apply(path,*flags):
    subprocess.run(["git","-c","core.autocrlf=false","apply","--no-index",*flags,str(path)],cwd=overlay,env=env,check=True)
for i,(folder,patch_name,expected) in enumerate(patches):
    raw=(folder/patch_name).read_bytes()
    manifest=json.loads((folder/"hashes.json").read_text())
    assert sha(raw)==expected==manifest["patch"]
    names=sorted(set(re.findall(r"^\+\+\+ b/(runtime/[^\r\n]+)",raw.decode(),re.M)))
    assert set(names)==set(manifest)-{"patch"}
    path=dest/f"input-{i}.patch"
    path.write_bytes(raw)
    if i == 0:
        sections = re.split(r"(?m)^--- a/", raw.decode())[1:]
        assert len(sections) == len(names)
        for section in sections:
            name = section.splitlines()[0]
            donor = (folder/name).read_bytes()
            captured = (frozen/name).read_bytes()
            body = "\n".join(line[1:] for line in section.splitlines() if line.startswith("+") and not line.startswith("+++"))
            assert sha(donor) == manifest[name][1] and sha(captured) == capture["worktree_paths"][name]
            assert body.encode() in norm(captured), name
        provenance.append({"input_patch":str(path),"SHA256":expected,"already_in_frozen_checkpoint":names})
        continue
    for name in names:
        assert name not in original
        inp=(frozen/name).read_bytes()
        assert sha(inp)==capture["worktree_paths"][name]
        original[name]=inp
        p=overlay/name
        p.parent.mkdir(parents=True,exist_ok=True)
        p.write_bytes(norm(inp))
        if i:
            assert sha(inp)==manifest[name][0] and sha((folder/"edit"/name).read_bytes())==manifest[name][1]
        else:
            assert sha((folder/name).read_bytes())==manifest[name][1]
    apply(path,"--check")
    apply(path)
    after={name:(overlay/name).read_bytes() for name in names}
    apply(path,"-R","--check")
    apply(path,"-R")
    for name in names:
        assert (overlay/name).read_bytes()==norm(original[name])
    patch_files={}
    for n,current in after.items():
        inp=original[n]
        output=current.replace(b"\n",b"\r\n") if b"\r\n" in inp else current
        if i:
            assert sha(output)==manifest[n][1],n
        scope=overlay/n
        scope.write_bytes(output)
        patch_files[n]=files[n]={"original":sha(inp),"result":sha(output),"payload":str(scope)}
        diffs.extend(difflib.unified_diff(inp.decode().splitlines(keepends=True),output.decode().splitlines(keepends=True),"a/"+n,"b/"+n))
    provenance.append({"input_patch":str(path),"SHA256":expected,"files":patch_files})
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
runtime=frozen/"runtime"
hdr={p.name for p in runtime.glob("*.h")}
inc={}
for p in runtime.iterdir():
    if p.suffix not in {".c",".h",".cpp",".cc"}: continue
    name=p.relative_to(frozen).as_posix()
    p=overlay/name if name in files else p
    inc[name]={"runtime/"+h for h in re.findall(r'^\s*#\s*include\s*"([^"]+)"', p.read_text(encoding="utf8"),re.M) if h in hdr}
upstream_changing="runtime/vk_exec.h"
dep={upstream_changing}
while True:
    more={src for src,uses in inc.items() if dep & uses}-dep
    if not more:break
    dep|=more
assert not any(n.endswith((".cpp",".cc")) for n in dep)
compiled={n for n in dep if n.endswith(".c")}
assert len(compiled)>=17
recompile={n for n in files if n.endswith(".c")}
unchanged={n:[upstream_changing] for n in sorted(compiled-recompile)}
recompile|=compiled
j={"label":"Verify current 64x64 render target seed from two prior native layouts before actual partial LOAD draw",
   "chain":[{"directory":base.name,"exe_sha256":check["exe_sha256"],"archive_sha256":check["archive_sha256"]}],
   "files":files,"recompile":sorted(recompile),"recompile_unchanged":unchanged,"patch":"reviewed.patch",
   "patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
(dest/"reviewed-input-provenance.json").write_text(json.dumps(provenance,indent=2)+"\n")
for n in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
p=(base/"run_probe.py").read_text().replace("choices=range(1, 8)","choices=range(1, 9)")
begin='        if options.current_image_alias:\n'
assert p.count(begin)==1
p=p.replace(begin,'        if options.current_image_alias == 8:\n'
             '            meta["native_checks_passed"] &= ("current image alias mode 8 seed from two native writers into 64x64 new LOAD, "\n'
             '                "247 scissored native draw pixels, 4096 exact readback pixels" in text)\n'
             '        elif options.current_image_alias:\n')
(dest/"run_probe.py").write_text(p)
print(dest,sha(patch),len(recompile))

