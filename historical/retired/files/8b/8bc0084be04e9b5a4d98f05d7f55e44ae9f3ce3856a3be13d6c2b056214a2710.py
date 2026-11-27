import difflib, hashlib, json, pathlib, shutil
root = pathlib.Path(__file__).resolve().parents[2]
prior = root / "build/diagnostic-next7-current-alias-sample"
base = root / "build/diagnostic-next7-current-alias-sample-numeric"
dest = root / "build/diagnostic-next7-current-alias-sample-gates"
dest.mkdir(exist_ok=True)
sha = lambda b: hashlib.sha256(b).hexdigest()
numeric = json.loads((base / "diagnostic.json").read_text())
recorded = json.loads((base / "checkpoint-verification.json").read_text())
chain = numeric["chain"] + [{"directory":base.name,"exe_sha256":recorded["exe_sha256"],"archive_sha256":recorded["archive_sha256"]}]
change = {
"runtime/vk_exec_probe.c": [
("""    CHECK(confirmed_writes == writes && confirmed_composed > composed,
          "drawing composed exact reads created no fabricated image writer");""",
"""    CHECK(confirmed_writes == writes && confirmed_composed > composed,
          "drawing composed exact reads created no fabricated image writer (mode %d, writes %llu->%llu, composition %llu->%llu)",
          mode, (unsigned long long)writes, (unsigned long long)confirmed_writes,
          (unsigned long long)composed, (unsigned long long)confirmed_composed);""")],
"runtime/vk_exec_draw.c": [
("""                int composed = restoring || historical ? 0 :
                    vk_texture_alias_sample_capture_locked(logical, &alias, &sample, &alias_shape, 0);
                if (composed < 0)""",
"""                int composed = restoring || historical ? 0 :
                    vk_texture_alias_sample_capture_locked(logical, &alias, &sample, &alias_shape, 0);
                if (cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
                    rt_log("vk: alias diagnostic direct slot %d member %d native %d history %d restore %d ordered %d captured %d",
                           logical, k, native, historical, restoring, ordered, composed);
                if (composed < 0)"""),
("""    int mode = vk_ctx()->feedback;
    if (vk_dlaa_swap_img || shape->tonemap_extent.width)
        return ordered ? VK_EXEC_GRAPHICS_COMPAT : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    const GfxShader *const shaders[]""",
"""    int mode = vk_ctx()->feedback;
    if (cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
        rt_log("vk: alias diagnostic lookup ordered %d pass %d fs %p tonemap %u",
               ordered, shape->in_pass, (void *)draw->state.fs, shape->tonemap_extent.width);
    if (vk_dlaa_swap_img || shape->tonemap_extent.width)
        return ordered ? VK_EXEC_GRAPHICS_COMPAT : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    const GfxShader *const shaders[]"""),
("""    if (outcome == VK_EXEC_GRAPHICS_READY)
        outcome = graphics_prepare_alias_samples(ex, draw);
    if (outcome == VK_EXEC_GRAPHICS_READY""",
"""    if (cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
        rt_log("vk: alias diagnostic direct observed status %d count %u", outcome, draw->sample_count);
    if (outcome == VK_EXEC_GRAPHICS_READY)
        outcome = graphics_prepare_alias_samples(ex, draw);
    if (cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS"))
        rt_log("vk: alias diagnostic direct prepared status %d count %u", outcome, draw->sample_count);
    if (outcome == VK_EXEC_GRAPHICS_READY""")
],
"runtime/vk_texture.c": [
("""    const TextureRegistration *history;
    int native;
    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT || native < 0) return 0;
    const TexSlot *slot = &tslots[native];
    const TextureRegistration *record = slot->registration;
    const Tex *entry = texture_binding_entry(slot, native);
    if (!record || slot->finalized || !entry || !entry->alias_fragment_owner) return 0;
    TexKey receiver;""",
"""    const TextureRegistration *history;
    int native = -1;
    const int registration = texture_registration_resolve(logical, &history, &native);
    const int trace = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS") != NULL;
    if (trace) rt_log("vk: alias diagnostic registration logical %d native %d status %d", logical, native, registration);
    if (registration != VK_TEXTURE_REGISTRATION_CURRENT || native < 0) return 0;
    const TexSlot *slot = &tslots[native];
    const TextureRegistration *record = slot->registration;
    const Tex *entry = texture_binding_entry(slot, native);
    if (trace) {
        TexKey key;
        if (record) make_key(&record->descriptor, &key);
        const Tex *exact = record ? nvn_hm_get(&by_key, &key) : NULL;
        rt_log("vk: alias diagnostic current registration %llu finalized %d cache %p image %p owner %d usage %#x exact %p image %p owner %d serial %llu/%llu",
               (unsigned long long)(record ? record->handle.id : 0), slot->finalized,
               (void *)entry, entry ? (void *)entry->pub.image : NULL, entry ? entry->alias_fragment_owner : 0,
               entry ? entry->pub.usage : 0, (void *)exact, exact ? (void *)exact->pub.image : NULL,
               exact ? exact->alias_fragment_owner : 0, (unsigned long long)(exact ? exact->t.serial : 0),
               (unsigned long long)(record ? record->descriptor.serial : 0));
    }
    if (!record || slot->finalized || !entry || !entry->alias_fragment_owner) return 0;
    TexKey receiver;"""),
("""    if (!same_but_swizzle(&receiver, &entry->key) || entry->t.L.size != record->descriptor.L.size ||
        !(entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || entry->released || entry->retiring ||
        entry->superseded || entry->overwritten) return -1;
    int status = image_alias_read_capture_locked(&entry->t, entry, alias, shape, force);
    if (status <= 0) return status;""",
"""    if (!same_but_swizzle(&receiver, &entry->key) || entry->t.L.size != record->descriptor.L.size ||
        !(entry->pub.usage & VK_IMAGE_USAGE_SAMPLED_BIT) || entry->released || entry->retiring ||
        entry->superseded || entry->overwritten) {
        if (trace) rt_log("vk: alias diagnostic receiver refused match %d bytes %llu/%llu released %d retiring %d superseded %d overwritten %d",
                          same_but_swizzle(&receiver, &entry->key), (unsigned long long)entry->t.L.size,
                          (unsigned long long)record->descriptor.L.size, entry->released, entry->retiring, entry->superseded, entry->overwritten);
        return -1;
    }
    int status = image_alias_read_capture_locked(&entry->t, entry, alias, shape, force);
    if (trace) rt_log("vk: alias diagnostic fragment capture status %d force %d", status, force);
    if (status <= 0) return status;""")]
}
files, diffs = {}, []
base_spec = json.loads((prior / "diagnostic.json").read_text())
for name, edits in change.items():
    index = base if name in numeric["files"] else prior
    exact = numeric["files"] if name in numeric["files"] else base_spec["files"]
    inp = (index / "archive-overlay" / name).read_bytes()
    assert sha(inp) == exact[name]["result"]
    eol = "\r\n" if b"\r\n" in inp else "\n"
    new = inp.decode().replace("\r\n", "\n")
    for before, after in edits:
        assert new.count(before) == 1, (name, before[:50], new.count(before))
        new = new.replace(before, after)
    new = new.replace("\n", eol).encode()
    outfile = dest / "archive-overlay" / name
    outfile.parent.mkdir(parents=True, exist_ok=True)
    outfile.write_bytes(new)
    diffs.extend(difflib.unified_diff(inp.decode().splitlines(keepends=True), new.decode().splitlines(keepends=True),
                                    "a/"+name, "b/"+name))
    files[name] = {"original":sha(inp),"result":sha(new),"payload":str(outfile)}
patch = "".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
for name in ("run_probe.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):
    shutil.copy2(base/name, dest/name)
j = {"label":"Trace exact alias sampling draw, registry gate and physical operation counters",
     "chain":chain,"files":files,"recompile":sorted(files),"patch":"reviewed.patch",
     "patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(j,indent=2)+"\n")
print(j["patch_sha256"], dest)

