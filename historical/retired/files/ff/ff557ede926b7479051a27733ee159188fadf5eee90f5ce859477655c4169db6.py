import hashlib, json, pathlib, shutil
w=pathlib.Path.cwd().resolve()
base=w/"build/next-joint-foundation-native"
p=w/"build/private-mfb-disjoint/pass-tail"
out=w/"build/diagnostic-next7-task-pointer-pass-tail"
out.mkdir(exist_ok=True)
a=json.loads((base/"checkpoint-verification.json").read_text())
capture=json.loads((base/"live-capture.json").read_text())
hashes=json.loads((p/"hashes.json").read_text())["exact-661be258"]
patch=p/"exact-661be258.patch"
sha=lambda f: hashlib.sha256(f.read_bytes()).hexdigest()
assert hashes["patch"]==sha(patch)=="d7cb531bbecc07d7c7f0517f56d61a219cd06b648b8178febea44bfea0880457"
rows={}
for name,pair in hashes.items():
    if name=="patch":continue
    payload=out/"archive-overlay"/name
    payload.parent.mkdir(parents=True,exist_ok=True)
    shutil.copy2(p/"exact-661be258"/name,payload)
    assert capture["worktree_paths"][name]==pair[0] and sha(payload)==pair[1]
    rows[name]={"original":pair[0],"result":pair[1],"payload":str(payload)}
for name in ("fg_companion.py","resource-path-game-stage.json","run_correctness.py","run_probe.py"):shutil.copy2(base/name,out/name)
shutil.copy2(patch,out/"reviewed.patch")
j={"label":"Retain exact transformed final pass across task pointer phase wait",
   "chain":[{"directory":base.name,"exe_sha256":a["exe_sha256"],"archive_sha256":a["archive_sha256"]}],
   "files":rows,"recompile":sorted(k for k in rows if k.endswith(".c")),
   "patch":"reviewed.patch","patch_sha256":hashes["patch"],"private_artifacts":True}
(out/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
print(out,hashes["patch"])

