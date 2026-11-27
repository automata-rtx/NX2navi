import hashlib, json, pathlib, difflib, shutil
root=pathlib.Path(__file__).resolve().parents[2]
work=root/"build"
base=work/"diagnostic-next7-current-alias-first-use"
numeric=work/"diagnostic-next7-current-alias-sample-numeric"
dest=work/"diagnostic-next7-current-alias-sampled-pixels"
dest.mkdir(exist_ok=True)
sha=lambda raw: hashlib.sha256(raw).hexdigest()
name="runtime/vk_exec_probe.c"
original=(numeric/"archive-overlay"/name).read_bytes()
assert sha(original)=="2575bd3d3e7c12deb7bfc8654eb713ac7b9330a5aeaa1f57c886e72331229c72"
raw=original.decode().replace("\r\n","\n")
pairs=[
("""    CHECK(vk_exec_pool_probe_finite_bindings() == finite_binds + (unsigned)finite, "actual scoped native bound set");
    if (finite || dynamic) {
        VkImage used = vk_exec_pool_probe_member(KIND, LEFT, 0);""",
"""    const uint64_t observed_finite = vk_exec_pool_probe_finite_bindings() - finite_binds;
    CHECK(observed_finite == (unsigned)finite, "actual scoped native bound set");
    VkImage used = VK_NULL_HANDLE, other = VK_NULL_HANDLE;
    if (finite || dynamic) {
        used = vk_exec_pool_probe_member(KIND, LEFT, 0);"""),
("""            VkImage other = vk_exec_pool_probe_member(KIND, RIGHT, 0);
            CHECK(other && other != old_image, "all per-invocation selected members use reconstructed bytes");""",
"""            other = vk_exec_pool_probe_member(KIND, RIGHT, 0);
            CHECK(other && other != old_image, "all per-invocation selected members use reconstructed bytes");"""),
("""        uint32_t target = UINT32_C(0xff000000) | ((uint32_t)expected[i] << 16) | ((uint32_t)expected[i] << 8);
        CHECK(pixels[i] == target, "current alias sample pixel %llu was %08x, expected %08x",
              (unsigned long long)i, pixels[i], target);""",
"""        // The authored fullscreen VS maps UV to ndc=uv*2-1. The guest graphics viewport has negative height.
        const size_t x = i % source_width, y = i / source_width;
        const uint8_t source_pixel = expected[(source_height - 1 - y) * source_width + x];
        uint32_t target = UINT32_C(0xff000000) | ((uint32_t)source_pixel << 16) | ((uint32_t)source_pixel << 8);
        CHECK(pixels[i] == target, "current alias sample pixel %llu was %08x, expected %08x",
              (unsigned long long)i, pixels[i], target);"""),
("""    printf("probe-vkexec: exact current alias %s sampled %llu correctly swizzled native pixels\\n",
        finite ? "finite pool" : dynamic ? "per-invocation pool" : "direct", (unsigned long long)count);""",
"""    printf("probe-vkexec: exact current alias %s sampled %llu correctly swizzled native pixels\\n",
        finite ? "finite pool" : dynamic ? "per-invocation pool" : "direct", (unsigned long long)count);
    printf("probe-vkexec: current alias sample mode %d native writes %llu->%llu compositions %llu->%llu finite binds +%llu physical old %p/slot17 %p/slot18 %p\\n",
        mode, (unsigned long long)writes, (unsigned long long)confirmed_writes, (unsigned long long)composed,
        (unsigned long long)confirmed_composed, (unsigned long long)observed_finite, (void *)old_image,
        (void *)used, (void *)other);""")]
for one,two in pairs:
    assert raw.count(one)==1,one
    raw=raw.replace(one,two)
if b"\r\n" in original:
    raw=raw.replace("\n","\r\n")
out=raw.encode()
payload=dest/"archive-overlay"/name
payload.parent.mkdir(parents=True,exist_ok=True)
payload.write_bytes(out)
patch="".join(difflib.unified_diff(original.decode().splitlines(keepends=True),raw.splitlines(keepends=True),"a/"+name,"b/"+name)).encode()
(dest/"reviewed.patch").write_bytes(patch)
j=json.loads((base/"diagnostic.json").read_text())
verify=json.loads((base/"checkpoint-verification.json").read_text())
new={"label":"Sample all 8192 aliased pixels with the guest's actual viewport orientation",
     "chain":j["chain"]+[{"directory":base.name,"exe_sha256":verify["exe_sha256"],"archive_sha256":verify["archive_sha256"]}],
     "files":{name:{"original":sha(original),"result":sha(out),"payload":str(payload)}},
     "recompile":[name],"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(new,indent=2)+"\n")
for n in ("run_probe.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(base/n,dest/n)
print(dest,sha(patch),sha(out))

