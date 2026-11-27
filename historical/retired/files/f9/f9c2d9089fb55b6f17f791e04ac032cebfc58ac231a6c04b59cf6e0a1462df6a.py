from difflib import unified_diff
from hashlib import sha256
import json
from pathlib import Path
import shutil

root=Path.cwd()
out=root/"build/diagnostic-next7-native-retained-pool-proof"
base=root/"build/next-joint-direct-texture-source"
verify=json.loads((base/"checkpoint-verification.json").read_text(encoding="utf-8"))
frozen=Path(verify["archive"]).parent/"worktree-frozen"
for field,digest in (("archive","archive_sha256"),("exe","exe_sha256")):
    with Path(verify[field]).open("rb") as stream:
        import hashlib
        assert hashlib.file_digest(stream,"sha256").hexdigest()==verify[digest]
reviewed=[]
files={}
def edit(path,work):
    old=(frozen/path).read_bytes()
    source=old.decode("utf-8")
    assert "\r\n" not in source
    edited=work(source)
    raw=edited.encode("utf-8")
    assert raw!=old
    dest=out/"archive-overlay"/path
    dest.parent.mkdir(parents=True,exist_ok=True)
    dest.write_bytes(raw)
    reviewed.extend(unified_diff(source.splitlines(True),edited.splitlines(True),fromfile="a/"+path,tofile="b/"+path))
    files[path]={"original":sha256(old).hexdigest(),"result":sha256(raw).hexdigest(),"payload":str(dest)}

def one(s,old,new):
    assert s.count(old)==1,old
    return s.replace(old,new)

def probe(s):
    s=one(s,'#include "vk_exec.h"\n','#include "vk_exec.h"\n#include "texture_resource.h"\n')
    anchor="static int test_sample_restore(const GfxBackend *b, uint8_t *guest) {"
    s=one(s,anchor,r'''static int probe_historical_draws(const GfxBackend *b, tex_t *source, tex_t *output, int slot,
    uint64_t handle, VkImage previous_image, const uint32_t *old_pixels, uint32_t *pixels,
    const NVNcopyRegion *region, VkTextureRegistrationScope **history) {
    tex_t replacement = *source;
    replacement.serial = nvn_new_serial();
    const unsigned side = region->width, count = side * side;
    for (unsigned i = 0; i < count; ++i) pixels[i] = old_pixels[i] ^ UINT32_C(0x00112080);
    CHECK(!nvn_swizzle(&replacement.d, 0, 0, pixels, side * sizeof *pixels, replacement.mem),
          "write distinct texture contents at the finalized object's original guest address");
    b->guest_written((uintptr_t)replacement.mem, replacement.L.size);
    vk_texture_register(slot, &replacement, NULL);

    uint64_t fence = b->submit(&handle, 1);
    CHECK(b->fence_wait(fence, UINT64_C(5000000000)), "ordinary current-slot draw completed after slot reuse");
    b->read_texels(output, NULL, region, (uint8_t *)pixels, side * sizeof *pixels, count * sizeof *pixels);
    for (unsigned i = 0; i < count; ++i)
        CHECK(pixels[i] == (old_pixels[i] ^ UINT32_C(0x00112080)), "current registration pixel %u was %08x", i, pixels[i]);
    const VkTexImage *current = vk_texture_get(&replacement);
    CHECK(current && current->image && current->image != previous_image, "replacement has its own physical image");
    const VkImage current_image = current->image;
    VkTextureRegistrationScope *prior = vk_exec_texture_registration_select(*history);
    vk_texture_lock();
    VkTextureSample selected;
    const VkTextureSampleStatus status = vk_texture_select_sample_locked(slot, 0, &selected);
    const int exact = status == VK_TEXTURE_SAMPLE_READY && selected.image && selected.image->image == previous_image &&
        selected.registration && selected.native_slot == -1 && selected.historical == VK_TEXTURE_REGISTRATION_EXACT;
    const uint64_t registration = selected.registration;
    vk_texture_unlock();
    vk_exec_texture_registration_select(prior);
    CHECK(exact, "held horizon selected the finalized registration's actual physical image");

    // This is the same actual recorder and submit path as backend submit_sync_capture, with the owned
    // earlier scope already established. Release it as soon as the recorded command owns its own use.
    vk_texture_new_submit();
    prior = vk_exec_texture_registration_select(*history);
    fence = vk_sync_submit(&handle, 1);
    vk_exec_texture_registration_select(prior);
    vk_texture_registration_scope_end(*history);
    *history = NULL;
    CHECK(b->fence_wait(fence, UINT64_C(5000000000)), "historical sampled command completed after scope release");
    b->read_texels(output, NULL, region, (uint8_t *)pixels, side * sizeof *pixels, count * sizeof *pixels);
    for (unsigned i = 0; i < count; ++i)
        CHECK(pixels[i] == old_pixels[i], "historical registration pixel %u was %08x, expected %08x", i, pixels[i], old_pixels[i]);
    b->texture_release(&replacement);
    printf("probe-vkexec: exact historical texture registration %llu used old VkImage %p instead of current %p; "
           "%u exact current and %u exact historical pixels after actual scope release\n",
           (unsigned long long)registration, (void *)previous_image, (void *)current_image, count, count);
    return 0;
}

static int test_sample_restore(const GfxBackend *b, uint8_t *guest, int history_only) {''')
    pref=r'''    const op_hdr empty[2] = {{OP_BEGIN, sizeof(op_hdr)}, {OP_END, sizeof(op_hdr)}};
    uint64_t advance = (uint64_t)(uintptr_t)empty;
    fence = b->submit(&advance, 1);
    CHECK(b->fence_wait(fence, UINT64_C(5000000000)), "earlier sample scene and allocator use retired");'''
    s=one(s,pref,r'''    if (history_only) {
        const VkTexImage *old = vk_texture_get(&source);
        CHECK(old && old->image, "ordinary warm source has a selected native image");
        const VkImage previous = old->image;
        VkTextureRegistrationScope *history = vk_texture_registration_scope_begin();
        b->texture_release(&source);
        int bad = probe_historical_draws(b, &source, &output, TEX_SLOT, handle, previous, expected, cold, &full, &history);
        vk_texture_registration_scope_end(history);
        b->texture_release(&output);
        b->pool_fini(&pool);
        return bad;
    }

'''+pref)
    s=one(s,"    int finite = mode == 4 || mode == 22, dynamic = mode == 5 || mode == 19 || mode == 20;",
"""    const int raw_only = mode == 30 || mode == 31;
    int finite = mode == 4 || mode == 22, dynamic = mode == 5 || mode == 19 || mode == 20 || mode == 31;""")
    s=one(s,"""    const VkTexImage *old = predecessor ? NULL : vk_texture_get(source);
    CHECK(predecessor ? !vk_texture_alias_probe_receiver_image(source) : old && old->image,
          "sampled receiver starts truly cold or keeps its explicitly tested earlier VkImage");
    const VkImage old_image = predecessor ? predecessor : old->image;""",
"""    const int cold = predecessor != VK_NULL_HANDLE || raw_only;
    const VkTexImage *old = cold ? NULL : vk_texture_get(source);
    CHECK(cold ? !vk_texture_alias_probe_receiver_image(source) : old && old->image,
          "sampled receiver starts truly cold or keeps its explicitly tested earlier VkImage");
    const VkImage old_image = cold ? predecessor : old->image;""")
    anchor="static int test_current_image_alias(const GfxBackend *b, uint8_t *guest, int mode) {"
    s=one(s,anchor,r'''static int probe_raw_samples(const GfxBackend *b, pool_t *physical, pool_t *imported, tex_t source[2]) {
    enum { SIDE = 64, COUNT = SIDE * SIDE, GUARDS = 32 };
    uint8_t expected[2][COUNT];
    uint8_t *staging[2], *observed[2];
    uint64_t writes, compositions, after_writes, after_compositions;
    vk_texture_alias_probe_counts(&writes, &compositions);
    _Alignas(8) uint8_t stream[4096];
    uint8_t *op = put(stream, OP_BEGIN, NULL, 0);
    for (unsigned i = 0; i < 2; ++i) {
        init_tex(&source[i], physical, 0x20000 + i * 0x20000, NVN_FORMAT_R8);
        source[i].serial = nvn_new_serial();
        source[i].d.width = source[i].d.height = SIDE;
        nvn_tex_layout(&source[i].d, &source[i].L);
        CHECK(source[i].L.size == COUNT, "raw-only R8 fixture uses precisely the mapped producer extent");
        for (unsigned p = 0; p < COUNT; ++p)
            expected[i][p] = (uint8_t)(31 + 47 * i + 3 * (p % SIDE) + 5 * (p / SIDE));
        staging[i] = imported->mem + i * 0x10000;
        observed[i] = imported->mem + 0xb0000 + i * 0x10000;
        CHECK(!nvn_swizzle(&source[i].d, 0, 0, expected[i], SIDE, staging[i]), "tile actual input bytes");
        for (unsigned j = 0; j < GUARDS; ++j) staging[i][COUNT + j] = (uint8_t)(0x9b ^ i ^ j);
        b->guest_written((uintptr_t)staging[i], COUNT + GUARDS);
        const p_copy_b2b seed = {(uintptr_t)staging[i], (uintptr_t)source[i].mem, COUNT + GUARDS};
        op = put(op, OP_COPY_B2B, &seed, sizeof seed);
    }
    CHECK(xf_submit(b, stream, op), "real GPU B2B initializes both physical raw-only sources");
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!vk_texture_alias_probe_receiver_image(&source[i]), "no image has supplied the prospective raw receiver");
        memset(staging[i], 0xE3, COUNT + GUARDS);
        b->guest_written((uintptr_t)staging[i], COUNT + GUARDS);
    }
    CHECK(!test_current_alias_sample(b, imported, &source[0], expected[0], 30, VK_NULL_HANDLE),
          "ordinary no-UBO direct raw-only sampled draw");
    const int pool_bad = test_current_alias_sample(b, imported, &source[1], expected[1], 31, VK_NULL_HANDLE);
    vk_texture_alias_probe_counts(&after_writes, &after_compositions);
    CHECK(after_writes == writes && after_compositions >= compositions + 2,
          "raw-only preparation emitted no guest image writer");
    op = put(stream, OP_BEGIN, NULL, 0);
    for (unsigned i = 0; i < 2; ++i) {
        const p_copy_b2b copy = {(uintptr_t)source[i].mem + COUNT, (uintptr_t)observed[i], GUARDS};
        op = put(op, OP_COPY_B2B, &copy, sizeof copy);
    }
    CHECK(xf_submit(b, stream, op), "native post-draw readback of the raw source guards");
    for (unsigned i = 0; i < 2; ++i) {
        b->guest_read((uintptr_t)observed[i], GUARDS);
        for (unsigned j = 0; j < GUARDS; ++j)
            CHECK(observed[i][j] == (uint8_t)(0x9b ^ i ^ j), "unchanged source guard %u/%u", i, j);
    }
    CHECK(!pool_bad, "ordinary no-UBO per-invocation pool raw-only sampled draw");
    printf("probe-vkexec: no-UBO direct and per-invocation pool, two distinct raw-only B2B sources, "
           "%u sampled pixels each, %u exact raw guards and unchanged image writer count\n", COUNT, 2 * GUARDS);
    return 0;
}

static int test_retained_textures(const GfxBackend *b, uint8_t *guest) {
    if (test_sample_restore(b, guest, 1)) return 1;
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x189,
        .mem = (uint8_t *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000, .game_mem = guest + 0xa00000};
    pool_t imported = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .size = 0x100000, .game_mem = guest + 0x800000};
    CHECK(b->pool_init(&physical, &physical) && b->pool_init(&imported, &imported), "physical-only and host staging pools");
    tex_t sources[2] = {0};
    const int bad = probe_raw_samples(b, &physical, &imported, sources);
    for (unsigned i = 0; i < 2; ++i)
        if (sources[i].serial) b->texture_release(&sources[i]);
    b->pool_fini(&imported);
    b->pool_fini(&physical);
    return bad;
}

'''+anchor)
    s=one(s,"    int sample_only = sample_probe && !strcmp(sample_probe, \"1\");",
"""    int sample_only = sample_probe && !strcmp(sample_probe, "1");
    const int retained_textures_only = rt_knob("PROBE_RETAINED_TEXTURES", "0") == 1;""")
    s=one(s,"""    if (current_alias_only && current_alias == 20) {
        bad = test_current_bound_d32_alias(b, guest);""",
"""    if (retained_textures_only) {
        bad = test_retained_textures(b, guest);
    } else if (current_alias_only && current_alias == 20) {
        bad = test_current_bound_d32_alias(b, guest);""")
    s=one(s,"        bad = test_sample_restore(b, guest);","        bad = test_sample_restore(b, guest, 0);")
    s=one(s,"""    if (fallback_only) {
        vk_pipeline_stop_preparation();""",
"""    if (fallback_only || retained_textures_only) {
        vk_pipeline_stop_preparation();""")
    s=one(s,"""    long errors = vk_validation_errors_total();
    if (segmented_only) {""",
"""    long errors = vk_validation_errors_total();
    if (retained_textures_only) {
        printf("probe-vkexec: retained historical and raw-only textures %s (%ld validation errors)\\n",
               bad || errors ? "FAILED" : "passed", errors);
        return !!(bad || errors);
    }
    if (segmented_only) {""")
    s=one(s,"""    if (finite || dynamic) {
        used = vk_exec_pool_probe_member(KIND, LEFT, 0);""",
"""    if ((finite || dynamic) && !raw_only) {
        used = vk_exec_pool_probe_member(KIND, LEFT, 0);""")
    s=one(s,"""    const size_t count = (size_t)source_width * source_height;
    uint32_t *pixels = malloc(count * sizeof *pixels);""",
"""    const size_t count = (size_t)source_width * source_height;
    size_t mismatch_count = 0;
    uint32_t *pixels = malloc(count * sizeof *pixels);""")
    s=one(s,"""        CHECK(pixels[i] == target, "current alias sample pixel %llu was %08x, expected %08x",
              (unsigned long long)i, pixels[i], target);
    }
    free(pixels);
    b->texture_release(&output);""",
"""        if (raw_only && pixels[i] != target) {
            if (mismatch_count < 4)
                printf("probe-vkexec: raw-only sample mode %d mismatch x=%zu y=%zu actual=%08x expected=%08x\\n",
                       mode, x, y, pixels[i], target);
            ++mismatch_count;
        }
        if (!raw_only)
            CHECK(pixels[i] == target, "current alias sample pixel %llu was %08x, expected %08x",
                  (unsigned long long)i, pixels[i], target);
    }
    free(pixels);
    b->texture_release(&output);
    if (raw_only) {
        printf("probe-vkexec: raw-only sample mode %d native pixels exact %zu/%zu\\n", mode, count - mismatch_count, count);
        if (mismatch_count) return 1;
        if (dynamic) {
            extern unsigned vk_exec_pool_probe_issued_raw_members(void);
            CHECK(vk_exec_pool_probe_issued_raw_members() == 3, "actual bound descriptor set owns both reconstructed raw views");
        }
    }""")
    return s

def raw_trace(s):
    s=one(s,'    const char *probe = alias->buffer_count ? cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS") : NULL;',
"""    const char *probe = alias->buffer_count ? cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS") : NULL;
    const char *retained_probe = alias->buffer_count ? cfg_get("NX2NAVI_PROBE_RETAINED_TEXTURES") : NULL;""")
    return one(s,'        if (probe && (!strcmp(probe, "24") || !strcmp(probe, "25") || !strcmp(probe, "26"))) {',
'''        if ((retained_probe && !strcmp(retained_probe, "1")) ||
            (probe && (!strcmp(probe, "24") || !strcmp(probe, "25") || !strcmp(probe, "26")))) {''')

def pool_trace(s):
    s=one(s,"""static uint64_t pool_probe_exact_dispatches;""",r'''
// Private native fixture proof. Read the exact currently bound indexed publication.
static unsigned pool_probe_issued_raw_members;
unsigned vk_exec_pool_probe_issued_raw_members(void) {
    return __atomic_load_n(&pool_probe_issued_raw_members, __ATOMIC_RELAXED);
}

static void pool_probe_record_raw_members(VkExec *ex, VkDescriptorSet set) {
    if (rt_knob("PROBE_RETAINED_TEXTURES", "0") != 1) return;
    plat_mutex_lock(&pool_mt);
    for (int i = 0; i < PL.nsets; ++i) if (PL.sets[i] == set) {
        unsigned issued = 0;
        vk_texture_lock();
        for (unsigned member = 0; member < 2; ++member) {
            unsigned logical = 17 + member;
            unsigned descriptor = 2 * VK_POOL_TEX + logical;
            VkImage image = PL.cur == i ? PL.image[descriptor] : VK_NULL_HANDLE;
            VkImageView view = PL.cur == i ? PL.view[descriptor] : VK_NULL_HANDLE;
            int owner = image && view && vk_texture_publication_contains_image_locked(PL.publication[i], descriptor, image);
            int reconstructed = owner && vk_texture_publication_alias_locked(PL.publication[i], descriptor, image);
            if (reconstructed) issued |= 1u << member;
            rt_log("vk: retained-pool actual bind scene %llu set %p index %d current %d slot %u image %p view %p "
                   "owner %d reconstructed %d wanted-reconcile %d rebuild %d synced %llu/%llu updates %u",
                   (unsigned long long)ex->fence, (void *)set, i, PL.cur, logical, (void *)image, (void *)view,
                   owner, reconstructed, PL.wanted_reconcile, PL.set_rebuild[i],
                   (unsigned long long)PL.set_synced[i], (unsigned long long)PL.logn, PL.publication_updates);
        }
        vk_texture_unlock();
        __atomic_store_n(&pool_probe_issued_raw_members, issued, __ATOMIC_RELAXED);
        break;
    }
    plat_mutex_unlock(&pool_mt);
}

static uint64_t pool_probe_exact_dispatches;''')
    s=one(s,"""        vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 2, 1, &pool, 0, NULL);""",
"""        vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 2, 1, &pool, 0, NULL);
        pool_probe_record_raw_members(ex, pool);""")
    return one(s,"""        member->installed = 1;
    }
    if (exact) {""",r'''        member->installed = 1;
        if (rt_knob("PROBE_RETAINED_TEXTURES", "0") == 1)
            rt_log("vk: retained-pool installed set %p index %d slot %u kinds 0x%x image %p",
                   (void *)PL.set, PL.cur, id, member->kinds, (void *)member->image.image);
    }
    if (exact) {''')

edit("runtime/vk_exec_draw.c",pool_trace)
edit("runtime/vk_exec_probe.c",probe)
edit("runtime/vk_texture.c",raw_trace)
patch=out/"reviewed.patch"
patch.write_bytes("".join(reviewed).encode("utf-8"))
diagnostic={
    "label":"Exact native historical and no-UBO raw-only sampled source fixture",
    "chain":[dict(directory=base.name,exe_sha256=verify["exe_sha256"],archive_sha256=verify["archive_sha256"])],
    "files":files,"recompile":list(files),"patch":patch.name,"patch_sha256":sha256(patch.read_bytes()).hexdigest(),"private_artifacts":True,
}
(out/"diagnostic.json").write_text(json.dumps(diagnostic,indent=2)+"\n",encoding="utf-8")
for name in ("resource-path-game-stage.json","fg_companion.py","terminal_report.py","run_correctness.py"):
    shutil.copyfile(base/name,out/name)
shutil.copyfile(root/"build/diagnostic-next7-field-texture-source/build_diagnostic.py",out/"build_diagnostic.py")
runner=(base/"run_probe.py").read_text(encoding="utf-8")
runner=one(runner,'parser.add_argument("--disable-ngx", action="store_true")\n',
    'parser.add_argument("--disable-ngx", action="store_true")\nparser.add_argument("--retained-textures", action="store_true")\n')
runner=one(runner,'modes = (\n',
    'modes = (\n    ("retained-textures", options.retained_textures, "PROBE_RETAINED_TEXTURES",\n'
    '     "probe-vkexec: retained historical and raw-only textures passed"),\n')
runner=one(runner,'if disable_ngx or mesh_probe:\n',
    'if options.retained_textures:\n    settings.update(FEEDBACK="0", GPA_TWIN_MAX_KB="0", IMAGE_BASELINE_TRACE="1")\n'
    'if disable_ngx or mesh_probe:\n')
(out/"run_probe.py").write_text(runner,encoding="utf-8")
print("Exact private fixture",diagnostic["patch_sha256"])
