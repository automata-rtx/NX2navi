import difflib, hashlib, json, os, pathlib, re, shutil, subprocess
root=pathlib.Path.cwd().resolve()
work=root/"build"
strict=work/"next-joint-foundation-native"
frozen=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")/strict.name/"worktree-frozen"
parents=[work/"diagnostic-next7-current-alias-target-load",work/"diagnostic-next7-current-alias-target-cancel"]
base=parents[-1]
dest=work/"diagnostic-next7-current-alias-preclobber"
dest.mkdir(exist_ok=True)
abi=work/"private-native-image-relocate"
phase=work/"private-mfb-disjoint/pass-tail"
owner=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime/current-alias-preclobber-paired")
patches=[
(abi,"reviewed.patch","2b2a5c215d6e690e2de65688faffa2f5d573b95f23c91bf230adfba0268f32dd"),
(phase,"exact-661be258.patch","d7cb531bbecc07d7c7f0517f56d61a219cd06b648b8178febea44bfea0880457"),
(owner,"paired-review.patch","3ecc9f3e08eae3df2e27d9e926e5c030fb3f22087226f89226ac96c2bb350d05")]
h=lambda b:hashlib.sha256(b).hexdigest()
norm=lambda b:b.replace(b"\r\n",b"\n")
manifest=[json.loads((p/"diagnostic.json").read_text()) for p in parents]
capture=json.loads((strict/"live-capture.json").read_text())
check=json.loads((base/"checkpoint-verification.json").read_text())
original, current, provenance={}, {}, []
overlay=dest/"archive-overlay"
env=dict(os.environ,GIT_CEILING_DIRECTORIES=str(dest))
for i,(folder,name,sha) in enumerate(patches):
    patch=(folder/name).read_bytes()
    source_manifest=json.loads((folder/"hashes.json").read_text())
    if i==1: source_manifest=source_manifest["exact-661be258"]
    assert h(patch)==sha==source_manifest["patch"]
    touched=sorted(set(re.findall(r"^\+\+\+ b/(runtime/[^\r\n]+)",patch.decode(),re.M)))
    incoming={}
    rebased={}
    for path in touched:
        if path not in current:
            evidence=next((m["files"][path] for m in reversed(manifest) if path in m["files"]),None)
            p=pathlib.Path(evidence["payload"]) if evidence else frozen/path
            initial=p.read_bytes()
            assert h(initial)==(evidence["result"] if evidence else capture["worktree_paths"][path])
            original[path]=current[path]=initial
        target=overlay/path
        target.parent.mkdir(parents=True,exist_ok=True)
        target.write_bytes(norm(current[path]))
        if i!=1 and h(current[path])!=source_manifest[path][0]:
            assert i==2 and path=="runtime/vk_exec.h" and h(current[path])=="965c893f5874e4476939089fbb0279c3f6ba39b34999efff668a3a95b77ce126",(path,h(current[path]),source_manifest[path][0])
            before,after=(folder/"base"/path).read_bytes(),(folder/"edit"/path).read_bytes()
            assert [h(before),h(after)]==source_manifest[path]
            args=[dest/"merge-incoming",dest/"merge-author-before",dest/"merge-author-after"]
            for f,s in zip(args,(current[path],before,after)):f.write_bytes(norm(s))
            rebased[path]=subprocess.check_output(["git","merge-file","-p",*map(str,args)])
        incoming[path]=current[path]
    step=dest/f"input-{i}.patch"
    step.write_bytes(patch)
    for extra in (["--check"],[]):
        subprocess.run(["git","-c","core.autocrlf=false","apply","--no-index",*extra,str(step)],cwd=overlay,env=env,check=True)
    results={}
    for path in touched:
        result=(overlay/path).read_bytes()
        if b"\r\n" in original[path]:result=result.replace(b"\n",b"\r\n")
        if path in rebased:
            assert norm(result)==norm(rebased[path]),path
        elif i!=1:
            output=(folder/"edit"/path).read_bytes()
            assert h(output)==source_manifest[path][1] and norm(result)==norm(output),path
            result=output
        current[path]=result
        results[path]={"before":h(incoming[path]),"after":h(result)}
    provenance.append({"reviewed":str(step),"sha256":sha,"roots":results})
files,diffs={},[]
for n in current:
    a,b=original[n],current[n]
    p=overlay/n
    p.write_bytes(b)
    files[n]={"original":h(a),"result":h(b),"payload":str(p)}
    patch_after=norm(b).replace(b"\n",b"\r\n") if b"\r\n" in a else norm(b)
    diffs.extend(difflib.unified_diff(a.decode().splitlines(keepends=True),patch_after.decode().splitlines(keepends=True),"a/"+n,"b/"+n))
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
j={"label":"Retain verified old physically bound producer through actual new incompatible native overwrite",
   "chain":manifest[-1]["chain"]+[{"directory":base.name,"exe_sha256":check["exe_sha256"],"archive_sha256":check["archive_sha256"]}],
   "files":files,"recompile":sorted(n for n in files if n.endswith(".c")),
   "patch":"reviewed.patch","patch_sha256":h(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
(dest/"reviewed-input-provenance.json").write_text(json.dumps(provenance,indent=2)+"\n")
for n in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
runner=(base/"run_probe.py").read_text().replace("choices=range(1, 10)","choices=range(1, 11)")
anchor="        if options.current_image_alias == 9:\n"
assert runner.count(anchor)==1
runner=runner.replace(anchor,
    '        if options.current_image_alias == 10:\n'
    '            meta["native_checks_passed"] &= ("current image alias mode 10 old physical bound image" in text and\n'
    '                "8192 earlier and 8192 current native pixels verified after the real prefix" in text and\n'
    '                "preserved 7680 earlier bytes, applied 512 later bytes, and matched 8192 native receiver pixels" in text)\n'
    '        elif options.current_image_alias == 9:\n')
(dest/"run_probe.py").write_text(runner)
print(dest,j["patch_sha256"],j["recompile"])

