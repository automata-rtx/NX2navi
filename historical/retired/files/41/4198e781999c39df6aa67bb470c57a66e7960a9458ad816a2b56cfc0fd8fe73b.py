import difflib, hashlib, json, pathlib, shutil
root=pathlib.Path(__file__).resolve().parents[2]
work=root/"build"
before=work/"diagnostic-next7-current-alias-sample"
base=work/"diagnostic-next7-current-alias-sampled-pixels"
dest=work/"diagnostic-next7-current-alias-broad-gates"
dest.mkdir(exist_ok=True)
sha=lambda raw: hashlib.sha256(raw).hexdigest()
inputs={
"runtime/vk_exec_probe.c": (base, [
("""    CHECK(confirmed_writes == writes && confirmed_composed > composed,
          "drawing composed exact reads created no fabricated image writer");""",
"""    rt_log("vk: alias dynamic post-draw mode %d physical producers %llu->%llu compositions %llu->%llu", mode,
           (unsigned long long)writes, (unsigned long long)confirmed_writes, (unsigned long long)composed,
           (unsigned long long)confirmed_composed);
    CHECK(confirmed_writes == writes && confirmed_composed > composed,
          "drawing composed exact reads created no fabricated image writer");""")]),
"runtime/vk_exec_draw.c": (before, [
("""    int status = vk_texture_alias_sample_capture_locked((int)id, &selected.read, &selected.sample, &selected.image, force);
    if (status <= 0) {""",
"""    int status = vk_texture_alias_sample_capture_locked((int)id, &selected.read, &selected.sample, &selected.image, force);
    if ((id == 17 || id == 18) && cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
        rt_log("vk: alias dynamic capture member %u kind %u force %d status %d finite %d", id, kind, force, status, request->indices != NULL);
    if (status <= 0) {"""),
("""    if (PL.registration_gone[id] == POOL_SOURCE_REFUSED) return 0;
    const PoolSlot *slot = &PL.ps[id];""",
"""    if ((id == 17 || id == 18) && cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
        rt_log("vk: alias dynamic receipt member %u kinds %#x missing %d kind2 image %p canonical %d",
               id, kinds, PL.registration_gone[id], (void *)PL.image[2 * VK_POOL_TEX + id], PL.ps[id].selected.canonical);
    if (PL.registration_gone[id] == POOL_SOURCE_REFUSED) return 0;
    const PoolSlot *slot = &PL.ps[id];"""),
("""        tex_info_full_sample(ex, &r, tok ? id | 1ull << 63 : 0, 0, 1, &ii, &img, 0, &selected, &current_sample);
        if (selected.refused""",
"""        tex_info_full_sample(ex, &r, tok ? id | 1ull << 63 : 0, 0, 1, &ii, &img, 0, &selected, &current_sample);
        if ((id == 17 || id == 18) && cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
            rt_log("vk: alias dynamic fill member %u kind %d token %llu registration state %d selected reg %llu image %p refused %d",
                   id, k, (unsigned long long)tok, status, (unsigned long long)selected.registration, (void *)img, selected.refused);
        if (selected.refused"""),
("""    uint32_t kinds = vk_exec_pool_shader_kinds(draw->state.vs) | vk_exec_pool_shader_kinds(draw->state.fs) |
                     vk_exec_pool_shader_kinds(draw->state.ts);
    // A late 3D view""",
"""    uint32_t kinds = vk_exec_pool_shader_kinds(draw->state.vs) | vk_exec_pool_shader_kinds(draw->state.fs) |
                     vk_exec_pool_shader_kinds(draw->state.ts);
    if (cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
        rt_log("vk: alias dynamic pipeline ordered %d prefix %d kinds %#x finite only %d", ordered, allow_prefix, kinds, finite_only);
    // A late 3D view"""),
("""        graphics_pool_restore = NULL;
        if (ready && !aliases.refused && !graphics_pool_alias_pending(&aliases))""",
"""        graphics_pool_restore = NULL;
        if (cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
            rt_log("vk: alias dynamic issue scene %llu/%llu kinds %#x finite %d ready %d eligible %d missing %u reason %u deferred %d restore %d alias count %u refused %d pending %d",
                   (unsigned long long)read.scene, (unsigned long long)read.ordinal, kinds, indices != NULL, ready,
                   eligible, missing, reason, vk_texture_deferred(), request.restore != NULL,
                   aliases.count, aliases.refused, graphics_pool_alias_pending(&aliases));
        if (ready && !aliases.refused && !graphics_pool_alias_pending(&aliases))""")
])}
rows, diffs={},[]
for name,(folder,pairs) in inputs.items():
    inp=(folder/"archive-overlay"/name).read_bytes()
    exact=json.loads((folder/"diagnostic.json").read_text())["files"][name]["result"]
    assert sha(inp)==exact
    current=inp.decode().replace("\r\n","\n")
    for old,new in pairs:
        assert current.count(old)==1,(name,old[:50])
        current=current.replace(old,new)
    if b"\r\n" in inp:current=current.replace("\n","\r\n")
    data=current.encode()
    payload=dest/"archive-overlay"/name
    payload.parent.mkdir(parents=True,exist_ok=True)
    payload.write_bytes(data)
    rows[name]={"original":sha(inp),"result":sha(data),"payload":str(payload)}
    diffs.extend(difflib.unified_diff(inp.decode().splitlines(keepends=True),current.splitlines(keepends=True),"a/"+name,"b/"+name))
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
baseline=json.loads((base/"diagnostic.json").read_text())
verify=json.loads((base/"checkpoint-verification.json").read_text())
out={"label":"Trace actual whole-set member acquisition before dynamic alias draw",
     "chain":baseline["chain"]+[{"directory":base.name,"exe_sha256":verify["exe_sha256"],"archive_sha256":verify["archive_sha256"]}],
     "files":rows,"recompile":sorted(rows),"patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(out,indent=2)+"\n")
for n in ("run_probe.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
print(dest,sha(patch))

