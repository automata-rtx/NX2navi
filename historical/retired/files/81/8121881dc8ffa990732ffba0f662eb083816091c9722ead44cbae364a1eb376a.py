import difflib, hashlib, json, pathlib, shutil
root=pathlib.Path(__file__).resolve().parents[2]
work=root/"build"
prior=work/"diagnostic-next7-current-alias-sample"
base=work/"diagnostic-next7-current-alias-dynamic"
dest=work/"diagnostic-next7-current-alias-native-publication"
dest.mkdir(exist_ok=True)
sha=lambda b: hashlib.sha256(b).hexdigest()
inputs={
"runtime/vk_texture_uses.h":(prior,[
("""    if (!set || descriptor >= set->entry_limit || !image || texture_uses.nodes >= TEXTURE_USE_LIMIT) return 0;
    for (const TextureNativeUse *p = set->native; p; p = p->next)
        if (p->descriptor == descriptor)
            return p->image == image && p->alias == alias && (alias || !vk_mem_image_hold_retired(p->hold));
    TextureNativeUse *use = malloc(sizeof *use);
    if (!use) return 0;""",
"""    if (!set || descriptor >= set->entry_limit || !image || texture_uses.nodes >= TEXTURE_USE_LIMIT) {
        if (alias) rt_log("vk: alias owner bounds pub %p descriptor %u limit %u image %p nodes %llu",
                         (void *)set, descriptor, set ? set->entry_limit : 0, (void *)image,
                         (unsigned long long)texture_uses.nodes);
        return 0;
    }
    for (const TextureNativeUse *p = set->native; p; p = p->next)
        if (p->descriptor == descriptor) {
            int current = p->image == image && p->alias == alias && (alias || !vk_mem_image_hold_retired(p->hold));
            if (alias && !current) rt_log("vk: alias owner conflict pub %p descriptor %u requested image %p alias %p installed image %p alias %p hold %p last batch %llu",
                                          (void *)set, descriptor, (void *)image, (void *)alias, (void *)p->image,
                                          (void *)p->alias, (void *)p->hold, (unsigned long long)set->last_batch);
            return current;
        }
    TextureNativeUse *use = malloc(sizeof *use);
    if (!use) {
        if (alias) rt_log("vk: alias owner allocation failed pub %p descriptor %u", (void *)set, descriptor);
        return 0;
    }""")
]),
"runtime/vk_exec_draw.c":(base,[
("""        if (alias && !vk_texture_publication_retain_alias_locked(PL.publication[owner], entry, image, alias))
            rt_fatal("vk: reconstructed pool descriptor has no owner");""",
"""        if (alias && !vk_texture_publication_retain_alias_locked(PL.publication[owner], entry, image, alias))
            rt_fatal("vk: reconstructed pool descriptor has no owner (set %d / current %d slot %u kind %u pub %p alias %p request %p image %p view %p)",
                    owner, PL.cur, id, binding, (void *)PL.publication[owner], (void *)alias,
                    (void *)member, (void *)image, (void *)view);""")
])}
rows,diffs={},[]
for n,(folder,pairs) in inputs.items():
    spec=json.loads((folder/"diagnostic.json").read_text())
    raw=(folder/"archive-overlay"/n).read_bytes()
    assert sha(raw)==spec["files"][n]["result"]
    s=raw.decode().replace("\r\n","\n")
    for a,b in pairs:
        assert s.count(a)==1,(n,a)
        s=s.replace(a,b)
    if b"\r\n" in raw:s=s.replace("\n","\r\n")
    p=dest/"archive-overlay"/n
    p.parent.mkdir(parents=True,exist_ok=True)
    edited=s.encode()
    p.write_bytes(edited)
    rows[n]={"original":sha(raw),"result":sha(edited),"payload":str(p)}
    diffs.extend(difflib.unified_diff(raw.decode().splitlines(keepends=True),s.splitlines(keepends=True),"a/"+n,"b/"+n))
patch="".join(diffs).encode()
(dest/"reviewed.patch").write_bytes(patch)
j=json.loads((base/"diagnostic.json").read_text())
verified=json.loads((base/"checkpoint-verification.json").read_text())
spec={"label":"Attribute exact native ownership rejection during current alias descriptor publication", "chain":j["chain"]+[
    {"directory":base.name,"exe_sha256":verified["exe_sha256"],"archive_sha256":verified["archive_sha256"]}],
    "files":rows,"recompile":["runtime/vk_exec_draw.c","runtime/vk_texture.c"],
    "recompile_unchanged":{"runtime/vk_texture.c":["runtime/vk_texture_uses.h"]},
    "patch":"reviewed.patch","patch_sha256":sha(patch),"private_artifacts":True}
(dest/"diagnostic.json").write_text(json.dumps(spec,indent=2)+"\n")
for n in ("run_probe.py","run_correctness.py","fg_companion.py","resource-path-game-stage.json"):shutil.copy2(base/n,dest/n)
print(dest,sha(patch))

