import difflib, hashlib, json
from pathlib import Path

def sha(data):
    return hashlib.sha256(data).hexdigest()

out=Path("build/diagnostic-next7-pooled-dispatch-reflection")
prior=Path("build/diagnostic-next7-pooled-dispatch-exact")
owner=Path("build/private-pooled-dispatch-exact-witness-v3")
full=(out/"reviewed-full.patch").read_bytes()
assert sha(full)=="4a34615dcef30dfa0db1845910be2d67a7cf29f4eaec2428a829579b4da74d71"
previous=json.loads((prior/"verified-build.json").read_text())
assert previous["sha256"]=="823599003133a9ffc665bb176f98a1619a70c979382ebb30a0a2874227089ad9"
latest=json.loads((owner/"replacement-hashes.json").read_text())
name="runtime/vk_exec_probe.c"
for path, entry in previous["edits"].items():
    if path!=name:
        assert sha((owner/path).read_bytes())==latest[path]["corrected_sha256"]==entry["edited_source"]
before=(Path(previous["artifact_root"])/"archived-input"/name).read_bytes()
after=(owner/name).read_bytes()
assert sha(before)==previous["edits"][name]["edited_source"]
assert sha(after)==latest[name]["corrected_sha256"]=="2e9ec2dd9a2c7bbec0962671fdbd40181cad3350ad7eaf942238f6de76275444"
diff="".join(difflib.unified_diff(before.decode().splitlines(True),after.decode().splitlines(True),"a/"+name,"b/"+name)).encode()
parts=diff.splitlines()[3:]
assert sum(q.startswith(b"+") for q in parts) == sum(q.startswith(b"-") for q in parts) == 1
assert br'\"cb_slot\":0,\"cb_offset\":196' in after
(out/"reviewed.patch").write_bytes(diff)
old_spec=json.loads((prior/"diagnostic.json").read_text())
spec=dict(
    label="Exact pooled DispatchIndirect witness with corrected SSBO reflection",
    chain=old_spec["chain"]+[dict(directory=prior.name,exe_sha256=previous["sha256"],archive_sha256="9cd165d19fa6445e408d22524ced1d9c90326da7b0acd5a667a2fef247f0a320")],
    patch="reviewed.patch",patch_sha256=sha(diff),full_reviewed_patch_sha256=sha(full),private_artifacts=True,
    generator_inputs=["tools/make_dlaa_mask.py","tools/build_shaders.py","tools/make_pool_restore_probe.py"],
    generated_headers=old_spec["generated_headers"],
    files={name:dict(original=sha(before),result=sha(after),eol="lf")})
(out/"diagnostic.json").write_text(json.dumps(spec,indent=2))
print(diff.decode())
