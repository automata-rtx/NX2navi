import hashlib,json,pathlib,shutil
root=pathlib.Path.cwd().resolve()
base=root/"build/diagnostic-next7-current-alias-target-load"
dest=root/"build/diagnostic-next7-current-alias-target-cancel"
dest.mkdir(exist_ok=True)
owner=pathlib.Path("D:/NX2NaviPrivateDiagnostics/resource-path-image-lifetime/current-alias-target-cancel")
sha=lambda raw:hashlib.sha256(raw).hexdigest()
j=json.loads((base/"diagnostic.json").read_text())
v=json.loads((base/"checkpoint-verification.json").read_text())
m=json.loads((owner/"hashes.json").read_text())
patch=(owner/"paired-review.patch").read_bytes()
assert sha(patch)==m["patch"]=="36f9bac6d06e0c639a1e99536ea10086dba82c7e95425318df59850e723153c2"
rows={}
for name,(before,after) in ((name,value) for name,value in m.items() if name!="patch"):
    archived=(base/"archive-overlay"/name).read_bytes()
    assert sha(archived)==j["files"][name]["result"]==before
    edited=(owner/"edit"/name).read_bytes()
    assert sha(edited)==after
    dest_file=dest/"archive-overlay"/name
    dest_file.parent.mkdir(parents=True,exist_ok=True)
    dest_file.write_bytes(edited)
    rows[name]={"original":before,"result":after,"payload":str(dest_file)}
for n in ("run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
runner=(base/"run_probe.py").read_text().replace("choices=range(1, 9)","choices=range(1, 10)")
start="        if options.current_image_alias == 8:\n"
assert runner.count(start)==1
runner=runner.replace(start,'        if options.current_image_alias == 9:\n'
        '            meta["native_checks_passed"] &= "retired the native placement; 2 actual writers and 8192 preserved current pixels" in text\n'
        '        elif options.current_image_alias == 8:\n')
(dest/"run_probe.py").write_text(runner)
(dest/"reviewed.patch").write_bytes(patch)
spec={"label":"Prove tentative new-layout LOAD attachment retirement after an unissued actual draw",
      "chain":j["chain"]+[{"directory":base.name,"exe_sha256":v["exe_sha256"],"archive_sha256":v["archive_sha256"]}],
      "files":rows,"recompile":sorted(rows),"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(spec,indent=2)+"\n")
print(dest,sha(patch))

