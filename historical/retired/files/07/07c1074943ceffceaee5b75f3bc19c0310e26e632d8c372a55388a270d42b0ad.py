from hashlib import sha256
import json
from pathlib import Path
import re
import sys
from zipfile import ZipFile


here = Path(__file__).resolve().parent
baseline = Path(sys.argv[1]).resolve()
out = here / "frontend/runtime"
out.mkdir(parents=True, exist_ok=True)
changed = {}
inputs = {}
proof = json.loads((baseline / "verified-build.json").read_text())
manifest_path = baseline / "input-manifest.json"
archive = baseline / "source-overlay.zip"
assert sha256(manifest_path.read_bytes()).hexdigest() == proof["input_manifest_sha256"]
assert sha256(archive.read_bytes()).hexdigest() == proof["archive_sha256"]
manifest = json.loads(manifest_path.read_text())
assert manifest["sha256"] == proof["sha256"]
parent_sources = baseline / ("baseline-" + manifest["parent_exe_sha256"][:8])
if not parent_sources.is_dir():
    parent_sources = baseline / "baseline"


def read(name):
    path = "runtime/" + name
    if path in manifest["source_overlay"]:
        with ZipFile(archive) as sources:
            value = sources.read(path)
        expected = manifest["source_overlay"][path]
    else:
        value = (parent_sources / path).read_bytes()
        expected = manifest["effective_source_inputs"][path]
    assert sha256(value).hexdigest() == expected, name
    inputs[path] = expected
    return value.decode("utf-8")


def once(code, before, after):
    count = code.count(before)
    if count != 1:
        raise ValueError(f"Expected one original source anchor ({count}): {before!r}")
    return code.replace(before, after, 1)


obj = read("nvn_api_obj.c")
obj = once(obj, '#include "vk_sampler_pool_observer_nvn.inc"',
           '#include "vk_sampler_pool_observer_nvn.inc"\n#include "nvn_sampler_publication.h"\n'
           '#include "nvn_texture_pool_publication.inc"')
obj = once(obj, "    *(dpool_t *)arg_p(c, 0) = (dpool_t){arg_p(c, 1), (int64_t)arg_x(c, 2), (int32_t)arg_x(c, 3)};\n"
                '    NVN_LOG("TexturePool n=%d", (int)arg_x(c, 3));\n    ret_x(c, 1);',
           "    dpool_t descriptor = {arg_p(c, 1), (int64_t)arg_x(c, 2), (int32_t)arg_x(c, 3)};\n"
           '    NVN_LOG("TexturePool n=%d", descriptor.n);\n'
           "    ret_x(c, original_texture_pool_open(arg_p(c, 0), descriptor));")
obj = once(obj, "NVN_API(nvnTexturePoolFinalize) { (void)c; }",
           "NVN_API(nvnTexturePoolFinalize) { original_texture_pool_close(arg_p(c, 0)); }")
obj = once(obj, "    gfx_backend()->texture_register((int)arg_x(c, 1), arg_p(c, 2), arg_p(c, 3));",
           """    int cell = (int)arg_x(c, 1);
    const tex_t descriptor = *(const tex_t *)arg_p(c, 2);
    const view_t *requested = arg_p(c, 3);
    view_t view;
    if (requested) { view = *requested; requested = &view; }
    original_texture_pool_register(arg_p(c, 0), cell, &descriptor, requested);
    gfx_backend()->texture_register(cell, &descriptor, requested);""")
changed["nvn_api_obj.c"] = obj

cmd = read("nvn_api_cmd.c")
cmd = once(cmd, '#include "nvn_sampler_publication.h"',
           '#include "nvn_sampler_publication.h"\n#include "nvn_texture_pool_publication.h"')
cmd = once(cmd, "#define PIN_OPS (1ull << OP_SET_SAMP_POOL", "#define PIN_OPS (1ull << OP_SET_TEX_POOL | 1ull << OP_SET_SAMP_POOL")
cmd = once(cmd, "static unsigned command_resource_ref(uint32_t op, const void *payload, int delta, uint64_t now) {",
           """static unsigned command_resource_ref(uint32_t op, const void *payload, int delta, uint64_t now) {
    if (op == OP_SET_TEX_POOL) {
        const dpool_t *token = ((const p_set_pool *)payload)->pool;
        nvn_texture_pool_publication_ref(token, delta);
        return nvn_texture_pool_publication_token(token);
    }""")
cmd = cmd.replace("CMD_RECORDING_SAMPLER", "CMD_RECORDING_POOLS").replace("cmd_sampler_", "cmd_pool_")
cmd = cmd.replace("nvn_sampler_publication_stream(", "nvn_descriptor_pool_publication_stream(")
cmd = once(cmd, """        if (h->op != OP_SET_SAMP_POOL) continue;
        const dpool_t *token = ((const p_set_pool *)nvn_op_payload(h))->pool;
        nvn_sampler_publication_ref(token, 1);
        o->recording |= CMD_RECORDING_POOLS;""",
           """        if (h->op != OP_SET_SAMP_POOL && h->op != OP_SET_TEX_POOL) continue;
        if (command_resource_ref(h->op, nvn_op_payload(h), 1, 0)) o->recording |= CMD_RECORDING_POOLS;""")
cmd = once(cmd, "NVN_API(nvnCommandBufferSetTexturePool) { REC(cmd_of(c), OP_SET_TEX_POOL, p_set_pool)->pool = arg_p(c, 1); }",
           """NVN_API(nvnCommandBufferSetTexturePool) {
    cmd_t *o = cmd_of(c);
    const dpool_t *token = nvn_texture_pool_publication_record(arg_p(c, 1));
    REC(o, OP_SET_TEX_POOL, p_set_pool)->pool = token;
    if (nvn_texture_pool_publication_token(token)) o->recording |= CMD_RECORDING_POOLS;
}""")
changed["nvn_api_cmd.c"] = cmd

sampler = read("nvn_sampler_publication.inc")
start = sampler.index("void nvn_sampler_publication_stream(")
end = sampler.index("NvnSamplerAuthored *nvn_sampler_publication_capture(", start)
changed["nvn_sampler_publication.inc"] = sampler[:start] + sampler[end:]
sampler_header = read("nvn_sampler_publication.h")
changed["nvn_sampler_publication.h"] = re.sub(r"^void nvn_sampler_publication_stream\([^;]+;\n", "", sampler_header, count=1,
                                                flags=re.M)
assert changed["nvn_sampler_publication.h"] != sampler_header

exec_code = read("vk_exec.c")
exec_code = once(exec_code, '#include "nvn_sampler_publication.h"',
                '#include "nvn_sampler_publication.h"\n#include "nvn_texture_pool_publication.h"')
exec_code = exec_code.replace("nvn_sampler_publication_stream(", "nvn_descriptor_pool_publication_stream(")
exec_code = once(exec_code, "    const dpool_t *stopped_sampler;", "    const dpool_t *stopped_sampler, *stopped_texture;")
exec_code = once(exec_code, "static const dpool_t *cont_sampler(const uint8_t *state) {\n"
    "    const dpool_t *token;\n    memcpy(&token, state + offsetof(VkExec, samp_pool) - ST_LO, sizeof token);\n"
    "    return token;\n}", """static void continuation_pool_refs(const uint8_t *state, int delta) {
    const dpool_t *token;
    memcpy(&token, state + offsetof(VkExec, samp_pool) - ST_LO, sizeof token);
    nvn_sampler_publication_ref(token, delta);
    memcpy(&token, state + offsetof(VkExec, tex_pool) - ST_LO, sizeof token);
    nvn_texture_pool_publication_ref(token, delta);
}

static void exec_pool_refs(const VkExec *ex, int delta) {
    nvn_sampler_publication_ref(ex->samp_pool, delta);
    nvn_texture_pool_publication_ref(ex->tex_pool, delta);
}""")
exec_code = exec_code.replace("nvn_sampler_publication_ref(cont_sampler(c->st), -1);", "continuation_pool_refs(c->st, -1);")
exec_code = once(exec_code, "    nvn_sampler_publication_ref(c->stopped_sampler, -1);",
                "    nvn_sampler_publication_ref(c->stopped_sampler, -1);\n"
                "    nvn_texture_pool_publication_ref(c->stopped_texture, -1);")
exec_code = once(exec_code, "            nvn_sampler_publication_ref(ex->samp_pool, 1);\n            if (c->has_st)",
                "            exec_pool_refs(ex, 1);\n            if (c->has_st)")
exec_code = once(exec_code, "                ex->samp_pool = c->stopped_sampler;",
                "                ex->samp_pool = c->stopped_sampler;\n"
                "                nvn_texture_pool_publication_ref(c->stopped_texture, 1);\n"
                "                nvn_texture_pool_publication_ref(ex->tex_pool, -1);\n"
                "                ex->tex_pool = c->stopped_texture;")
exec_code = once(exec_code, "                    nvn_sampler_publication_ref(ex->samp_pool, 1);\n                    c->has_st = 1;",
                "                    exec_pool_refs(ex, 1);\n                    c->has_st = 1;")
exec_code = once(exec_code, "            nvn_sampler_publication_ref(ex->samp_pool, -1);\n            memcpy((uint8_t *)ex + ST_LO, mine, ST_HI - ST_LO);",
                "            exec_pool_refs(ex, -1);\n            memcpy((uint8_t *)ex + ST_LO, mine, ST_HI - ST_LO);")
exec_code = once(exec_code, "    nvn_sampler_publication_ref(c->ex.samp_pool, 1);", "    exec_pool_refs(&c->ex, 1);")
exec_code = once(exec_code, "    nvn_sampler_publication_ref(ex->samp_pool, -1);\n    ex->samp_pool = NULL;", 
                "    exec_pool_refs(ex, -1);\n    ex->samp_pool = ex->tex_pool = NULL;")
exec_code = once(exec_code, "            cont->stopped_sampler = ex->samp_pool;", "            cont->stopped_sampler = ex->samp_pool;\n"
                "            cont->stopped_texture = ex->tex_pool;\n"
                "            nvn_texture_pool_publication_ref(cont->stopped_texture, 1);")
exec_code = once(exec_code, "    case OP_SET_TEX_POOL: ex->tex_pool = ((const p_set_pool *)a)->pool, ex->tex_serial++; break;",
                """    case OP_SET_TEX_POOL: {
        const dpool_t *token = ((const p_set_pool *)a)->pool;
        if (ex->tex_pool != token) {
            nvn_texture_pool_publication_ref(token, 1);
            nvn_texture_pool_publication_ref(ex->tex_pool, -1);
            ex->tex_pool = token;
        }
        ex->tex_serial++;
        break;
    }""")
exec_code = once(exec_code, "    state = *ex;\n    // A pure render-enable operation may replace",
    "    state = *ex;\n"
    "    // Named publications use the ordinary replay path, including its same-operation deferred retry.\n"
    "    if (nvn_texture_pool_publication_identity(state.tex_pool).incarnation) return NULL;\n"
    "    // A pure render-enable operation may replace")
exec_code = once(exec_code,
    "        else if (h->op == OP_BEGIN || h->op == OP_SET_TEX_POOL || h->op == OP_SET_SAMP_POOL) continue;",
    """        else if (h->op == OP_SET_TEX_POOL) {
            if (nvn_texture_pool_publication_identity(((const p_set_pool *)payload)->pool).incarnation) return NULL;
        }
        else if (h->op == OP_BEGIN || h->op == OP_SET_SAMP_POOL) continue;""")
changed["vk_exec.c"] = exec_code

texture = read("vk_texture.c")
texture = once(texture, "static void tex_gen_bump(uint64_t addr) {",
               "static void texture_table_source_changed_locked(uint64_t address);\n\nstatic void tex_gen_bump(uint64_t addr) {\n"
               "    texture_table_source_changed_locked(addr);")
texture = once(texture, "        tex_gen_bump(e->key.addr);\n        return;\n    }\n    if (!++tex_gen) tex_gen = 1;",
               "        tex_gen_bump(e->key.addr);\n        return;\n    }\n    texture_table_source_changed_locked(e->key.addr);\n    if (!++tex_gen) tex_gen = 1;")
native_reuse = "if (vk_native_image_busy(q->pub.image)) continue;"
if native_reuse not in texture:
    texture = once(texture, "if ((native_custody_shape(q) || native_output_shape(q)) && vk_native_image_busy(q->pub.image)) continue;",
                   native_reuse)
texture = once(texture, "void vk_texture_release(const tex_t *t) {", 
               "static void texture_table_finalize_object_locked(uint64_t serial);\n\nvoid vk_texture_release(const tex_t *t) {")
texture = once(texture, "    lock();\n    rc_registry_finalize_object(rc_registry_runtime(), t->serial,",
               "    lock();\n    texture_table_finalize_object_locked(t->serial);\n    rc_registry_finalize_object(rc_registry_runtime(), t->serial,")
texture_marks_epoch = "    uint64_t samp_frame;"
# Carry an uncertainty guard separately from positive shader marks.
where = texture.index(texture_marks_epoch)
line = texture.index("\n", where)
texture = texture[:line] + "\n    uint64_t named_marks_guard_frame;\n    uint8_t named_table_selected;" + texture[line:]
guard = "now - e->samp_frame < disuse"
texture = once(texture, guard, "now - e->samp_frame < disuse ||\n            (e->named_marks_guard_frame && now - e->named_marks_guard_frame < disuse)")
start = texture.index("    marks_reads++;", texture.index("void vk_pool_marks_read("))
end = texture.index("    unlock();", start)
progress = texture[start:end]
texture = texture[:start] + "    marks_note_read(marked);\n" + texture[end:]
texture = once(texture, "void vk_pool_marks_read(const uint32_t *marks, uint32_t n) {",
           "static void marks_note_read(uint32_t marked) {\n" + progress + "}\n\n"
           "void vk_pool_marks_read(const uint32_t *marks, uint32_t n) {")
texture = once(texture, "    e->retiring = 0;   // it leaves retiring[] at the next retire_sweep",
               "    e->retiring = 0;   // it leaves retiring[] at the next retire_sweep\n"
               "    if (e->named_table_selected) vk_native_image_table_disuse(e->pub.image, 0);")
texture = once(texture, "        if (!e->retire_due && takes - e->retire_takes > VK_POOL_SETS) e->retire_due = vk_sync_issued();",
               """        if (e->named_table_selected) {
            e->retire_due = vk_native_image_busy(e->pub.image) ? 0 : done;
        } else if (!e->retire_due && takes - e->retire_takes > VK_POOL_SETS) e->retire_due = vk_sync_issued();""")
texture = once(texture, "        e->retiring = 1, e->retire_takes = takes, e->retire_due = 0, e->retire_frame = now;",
               "        e->retiring = 1, e->retire_takes = takes, e->retire_due = 0, e->retire_frame = now;\n"
               "        if (e->named_table_selected) vk_native_image_table_disuse(e->pub.image, 1);")
changed["vk_texture.c"] = texture.rstrip() + '\n\n#include "texture_table_members.inc"\n#include "texture_table_sample.inc"\n'
custody = read("vk_native_custody_memory.inc")
custody = once(custody, "static VkNativeImageHold *native_image_register(VkImage image) {",
               "static VkNativeImageHold *native_image_register(VkImage image, int required) {")
custody = once(custody, "    int output_plane;", "    int output_plane;\n    unsigned table_selected, table_disused, retired;")
custody = once(custody, '        if (!hold || next_native_generation == UINT64_MAX)\n            rt_fatal("vk: allocating native image owner");',
               '''        if (!hold || next_native_generation == UINT64_MAX) {
            if (required) rt_fatal("vk: allocating native image owner");
            free(hold);
            return NULL;
        }''')
assert custody.count("native_image_register(image);") in (2, 3)
custody = custody.replace("native_image_register(image);", "native_image_register(image, 1);")
custody = once(custody, "        *link = hold->next;\n        hold->next = NULL;",
               "        *link = hold->next;\n        hold->next = NULL;\n"
               "        __atomic_store_n(&hold->retired, 1, __ATOMIC_RELEASE);\n"
               "        if (hold->table_selected && hold->uses) vk_exec_texture_publications_request_reclaim();")
hold = (here / "native_view_custody.inc").read_text(encoding="utf-8").strip()
custody = once(custody, "int vk_native_image_busy(VkImage image) {",
               """void vk_native_image_table_disuse(VkImage image, int disused) {
    native_image_lock();
    VkNativeImageHold *hold = *native_image_link(image);
    if (hold && hold->table_selected) {
        __atomic_store_n(&hold->table_disused, (unsigned)disused, __ATOMIC_RELEASE);
        if (disused && hold->uses) vk_exec_texture_publications_request_reclaim();
    }
    plat_rmutex_unlock(&cmd_lock);
}

int vk_native_image_busy(VkImage image) {""")
changed["vk_native_custody_memory.inc"] = once(custody, "void vk_native_image_release(VkNativeImageHold *hold) {",
                                              hold + "\n\nvoid vk_native_image_release(VkNativeImageHold *hold) {")
header = read("vk_native_custody.h")
header = once(header, "int vk_native_image_busy(VkImage image);",
              "int vk_native_image_busy(VkImage image);\nvoid vk_native_image_table_disuse(VkImage image, int disused);")
changed["vk_native_custody.h"] = once(header, "VkNativeImageHold *vk_native_image_acquire(VkImage image);",
    "VkNativeImageHold *vk_native_image_acquire(VkImage image);\n"
    "// Caller has selected the live image/view under the texture lock. No pixel authority is implied.\n"
    "VkNativeImageHold *vk_native_image_hold_selected(VkImage image);\n"
    "int vk_native_image_hold_matches(const VkNativeImageHold *hold, VkImage image);\n"
    "void vk_native_image_retain(VkNativeImageHold *hold);\n"
    "int vk_native_image_hold_retired(const VkNativeImageHold *hold);")

uses = read("vk_texture_uses.h")
uses = once(uses, "struct TextureImagePublication {", """typedef struct TexturePublicationNative {
    VkNativeImageHold *hold;
    struct TexturePublicationNative *next;
} TexturePublicationNative;

struct TextureImagePublication {""")
uses = once(uses, "    TextureUseNode *pending;\n    uint32_t entry_limit", 
    "    TextureUseNode *pending;\n    TexturePublicationNative *pending_native;\n    uint32_t entry_limit")
uses = once(uses, "typedef struct TexturePublicationEntry { uint32_t index; TextureUseNode *use; } TexturePublicationEntry;",
    """typedef struct TexturePublicationEntry {
    uint32_t index;
    TextureUseNode *use;
    VkImage image;
    VkNativeImageHold *native;
} TexturePublicationEntry;

static int texture_publication_entry_live(const TexturePublicationEntry *entry) {
    return entry->use || entry->native;
}""")
uses = once(uses, "while (publication->entries[at].use && publication->entries[at].index != index)",
    "while (texture_publication_entry_live(&publication->entries[at]) && publication->entries[at].index != index)")
uses = once(uses, "if (old[i].use)\n        entries[texture_publication_entry_at", 
    "if (texture_publication_entry_live(&old[i]))\n        entries[texture_publication_entry_at")
uses = once(uses, "publication->entries[next].use; next = (next + 1) & mask", 
    "texture_publication_entry_live(&publication->entries[next]); next = (next + 1) & mask")
start = uses.index("void vk_texture_publication_update(")
end = uses.index("void vk_texture_publication_commit_updates(", start)
selection = (here / "selected_view_publication.inc").read_text(encoding="utf-8").strip()
uses = uses[:start] + selection + "\n\n" + uses[end:]
uses = once(uses, "    while (publication->pending) {",
    "    texture_publication_native_updates(publication);\n    while (publication->pending) {")
uses = once(uses, "    unlock();\n    return retired;\n}\nvoid vk_texture_publication_release(",
    """    for (uint32_t i = 0; !retired && i < publication->entry_capacity; i++)
        retired = vk_native_image_hold_retired(publication->entries[i].native);
    unlock();
    return retired;
}
void vk_texture_publication_release(""")
uses = once(uses, "    free(publication->entries);",
    """    texture_publication_native_updates(publication);
    for (uint32_t i = 0; i < publication->entry_capacity; i++)
        if (publication->entries[i].native) vk_native_image_release(publication->entries[i].native);
    free(publication->entries);""")
changed["vk_texture_uses.h"] = uses
sample = read("vk_cpu_sample_source.inc")
sample = once(sample, """int vk_cpu_sample_feedback_disjoint_locked(int id, uint16_t type, const VkExec *ex) {
    if (!vk_cpu_sample_direct_type(type) || !vk_cpu_sample_candidate_locked(id)) return 0;
    const TexSlot *slot = &tslots[id];""",
    """static int cpu_sample_feedback_slot_locked(const TexSlot *slot, int id, uint16_t type, const VkExec *ex) {
    if (!vk_cpu_sample_direct_type(type)) return 0;""")
sample = once(sample, "if (slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] && slot->ce != entry)",
    "if (id >= 0 && slot->ce && slot->cgen == agen[sinfo[id] & 0xffff] && slot->ce != entry)")
sample = once(sample, "void vk_cpu_sample_note_converted_locked(",
    """int vk_cpu_sample_feedback_disjoint_locked(int id, uint16_t type, const VkExec *ex) {
    return vk_cpu_sample_candidate_locked(id) && cpu_sample_feedback_slot_locked(&tslots[id], id, type, ex);
}

void vk_cpu_sample_note_converted_locked(""")
sample = once(sample, "int vk_cpu_sample_prepare_locked(int id, VkTextureSample *sample, VkCpuSampleRead *read) {",
    "static int cpu_sample_prepare_slot_locked(TexSlot *slot, int id, uint64_t registration, int cache_slot,\n"
    "                                          VkTextureSample *sample, VkCpuSampleRead *read) {")
sample = once(sample, """    if (!vk_cpu_sample_candidate_locked(id) || !vk_exec_recording_fence() || !rc_registry_position_valid(position))
        return VK_TEXTURE_SAMPLE_FALLBACK;
    TexSlot *slot = &tslots[id];""",
    """    if (!vk_exec_recording_fence() || !rc_registry_position_valid(position)) return VK_TEXTURE_SAMPLE_FALLBACK;""")
sample = once(sample, "    read->registration = sinfo[id] >> 16;", "    read->registration = registration;")
sample = once(sample, """    if (entry == &frozen) {
        // The exact prior registration may now be gone. Only this operation's recording owns the prepared version.""",
    """    if (entry == &frozen || !cache_slot) {
        // The owner of this binding keeps a copy of the selected view metadata through recording.""")
sample = once(sample, "        cpu_sample_detached_dispose(&frozen);\n        cpu_sample_reason(read, CPU_SAMPLE_RAW_IMPORT, RC_REGISTRY_OK);",
    "        if (entry == &frozen) cpu_sample_detached_dispose(&frozen);\n"
    "        else if (!pool_ctx) touch(entry);\n"
    "        cpu_sample_reason(read, CPU_SAMPLE_RAW_IMPORT, RC_REGISTRY_OK);")
sample = once(sample, "int vk_cpu_sample_recordable_locked(",
    """int vk_cpu_sample_prepare_locked(int id, VkTextureSample *sample, VkCpuSampleRead *read) {
    if (!vk_cpu_sample_candidate_locked(id)) {
        *sample = (VkTextureSample){0};
        *read = (VkCpuSampleRead){0};
        return VK_TEXTURE_SAMPLE_FALLBACK;
    }
    return cpu_sample_prepare_slot_locked(&tslots[id], id, sinfo[id] >> 16, 1, sample, read);
}

int vk_cpu_sample_recordable_locked(""")
changed["vk_cpu_sample_source.inc"] = sample
draw = read("vk_exec_draw.c")
draw = once(draw, '#include "vk_native_custody.h"', '#include "vk_native_custody.h"\n#include "vk_texture_table.h"')
draw = once(draw, "} SamplerIssued;\n", """} SamplerIssued;

typedef struct TextureTableRefresh TextureTableRefresh;
typedef struct {
    const VkExec *exec;
    RcRegistryPosition position;
    uint64_t pool, authored, generation, set_generation, part;
    VkDescriptorSet set;
    uint32_t index, live, kinds, cold, native_views, pending;
    uint8_t compute, replay;
} TextureTableIssued;
""")
draw = once(draw, "    SamplerIssued sampler_issue;", "    SamplerIssued sampler_issue;\n    TextureTableIssued table_issue;\n    TextureTableRefresh *table_retry;")
draw = once(draw, "    struct { VkBuffer buf; VmaAllocation alloc; const uint32_t *p; uint64_t fence; } rb[4];",
            "    struct { VkBuffer buf; VmaAllocation alloc; const uint32_t *p; uint64_t fence; int named; } rb[4];\n"
            "    int marks_named;")
draw = once(draw, "        vk_pool_marks_read(PL.rb[i].p, VK_POOL_TEX);",
            "        // A mark reports only a cell number. Mixed named publications cannot attribute it to a\n"
            "        // later global texture slot for disuse eviction.\n"
            "        if (!PL.rb[i].named) vk_pool_marks_read(PL.rb[i].p, VK_POOL_TEX);")
draw = once(draw, "    PL.rb[i].fence = ex->fence;\n    VkCommandBuffer cb = ex->cb;",
            "    PL.rb[i].fence = ex->fence;\n    PL.rb[i].named = __atomic_exchange_n(&PL.marks_named, 0, __ATOMIC_ACQ_REL);\n"
            "    VkCommandBuffer cb = ex->cb;")
draw = once(draw, "    cx->sampler_issue = (SamplerIssued){0};", "    cx->sampler_issue = (SamplerIssued){0};\n    cx->table_issue = (TextureTableIssued){0};")
draw = once(draw, "// Renderer teardown only: recording and queue work have stopped before descriptor publications are released.",
            "static void named_table_forget(void);\nstatic VkNativeImageHold *named_table_hold(uint32_t entry);\n"
            "static void named_table_issued(const VkExec *ex);\n\n"
            "// Renderer teardown only: recording and queue work have stopped before descriptor publications are released.")
draw = once(draw, "    free(dc_main.cpu_samples); dc_main.cpu_samples = NULL; dc_main.cpu_sample_capacity = 0;",
            "    named_table_retry_release(&dc_main);\n    free(dc_main.cpu_samples); dc_main.cpu_samples = NULL; dc_main.cpu_sample_capacity = 0;")
draw = once(draw, "        free(ctx->cpu_samples); ctx->cpu_samples = NULL; ctx->cpu_sample_capacity = 0;",
            "        named_table_retry_release(ctx);\n        free(ctx->cpu_samples); ctx->cpu_samples = NULL; ctx->cpu_sample_capacity = 0;")
draw = once(draw, "void vk_exec_draw_shutdown(void) {", "static void named_table_retry_release(DrawCtx *draw);\n\nvoid vk_exec_draw_shutdown(void) {")
draw = once(draw, "    sampler_publication_shutdown();\n    PL.ready = 0;",
            "    sampler_publication_shutdown();\n    named_table_forget();\n    PL.ready = 0;")
draw = once(draw, "        vk_texture_publication_update(PL.publication[owner], entry, PL.image[entry]);",
            "        vk_texture_publication_update_native(PL.publication[owner], entry, PL.image[entry], named_table_hold(entry));")
draw = once(draw, "// Capture the original authored version and the effective sampler policy at the real binding.",
            '#include "texture_table_draw.inc"\n\n// Capture the original authored version and the effective sampler policy at the real binding.')
draw = once(draw, "static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {\n    plat_mutex_lock(&pool_mt);",
            """static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {
    plat_mutex_lock(&named_table_planning);
    TextureTableRefresh named = named_table_prepare(ex, info);
    if (named.wait_turn) {
        plat_mutex_unlock(&named_table_planning);
        vk_exec_turn();
        plat_mutex_lock(&named_table_planning);
        named = named_table_prepare(ex, info);
        if (named.wait_turn) rt_fatal("vk: named texture preparation could not reach its original turn");
    }
    if (named.failure) {
        plat_mutex_unlock(&named_table_planning);
        if (named.failure == VK_CPU_SAMPLE_CANCELED) ex->dc->cpu_sample_canceled = 1;
        else if (named.failure != VK_TEXTURE_SAMPLE_DEFERRED)
            rt_fatal("vk: original named texture table unavailable at cell %u", named.failed_cell);
        return VK_NULL_HANDLE;
    }
    plat_mutex_lock(&pool_mt);
    named_table_compare(&named);""")
draw = once(draw, "void vk_exec_texture_publications_reclaim(uint64_t incoming_fence) {\n"
            "    if (!__atomic_exchange_n(&pool_reclaim_requested, 0, __ATOMIC_ACQ_REL)) return;",
            "static void named_table_collect_retired(void);\n\n"
            "void vk_exec_texture_publications_reclaim(uint64_t incoming_fence) {\n"
            "    if (!__atomic_exchange_n(&pool_reclaim_requested, 0, __ATOMIC_ACQ_REL)) return;\n"
            "    named_table_collect_retired();")
draw = once(draw, "        if (!same || (PL.sealed && (!matching || !pool_current())) ||\n"
            "                (!matching && __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE))) {",
            """        int named_current = named_table_matches(index, &named);
        int changing_image = named.cut ? !named_current : named_table.installed;
        if (!same || (PL.sealed && (!matching || (named.cut ? !named_current : !pool_current()))) ||
                ((!matching || changing_image) && __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE))) {""")
draw = once(draw, "        if (index != PL.cur || !pool_group_set_current(ex->fence)) pool_sync(ex, index);",
            """        int replay = named.replay;
        uint32_t cold = named.cold;
        if (named.cut) named_table_install(ex, index, &named);
        else {
            if (named_table.installed) { named_table_forget(); PL.wanted_reconcile = 1; }
            if (index != PL.cur || !pool_group_set_current(ex->fence)) pool_sync(ex, index);
        }""")
draw = once(draw, "        sampler_publication_bind(index, info, ex);",
            "        uint64_t part = sampler_publication_bind(index, info, ex);\n        named_table_bind(ex, info, index, part, replay, cold);")
draw = once(draw, "        sampler_overflow_collect(index);\n        plat_mutex_unlock(&pool_mt);\n        return set;",
            "        sampler_overflow_collect(index);\n        plat_mutex_unlock(&pool_mt);\n"
            "        plat_mutex_unlock(&named_table_planning);\n        return set;")
draw = once(draw, "        if (PL.cur_fence == ex->fence && !PL.sealed) {   // existing work only; no speculative first-set creation",
            "        if (!named_table.installed && !nvn_texture_pool_publication_identity(ex->tex_pool).incarnation &&\n"
            "            PL.cur_fence == ex->fence && !PL.sealed) {   // existing work only; no speculative first-set creation")
draw = once(draw, "    if (requirement && ((mesh && (!direct_mesh || !pool_mesh_leader)) ||",
            "    if (requirement && (nvn_texture_pool_publication_identity(ex->tex_pool).incarnation ||\n"
            "                        (mesh && (!direct_mesh || !pool_mesh_leader)) ||")
draw = draw.replace("    sampler_publication_issued(ex);", "    named_table_issued(ex);\n    sampler_publication_issued(ex);")
draw = once(draw, "        flat3d_pool_consuming = saved_flat3d;\n        vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 2, 1, &pool, 0, NULL);",
            """        flat3d_pool_consuming = saved_flat3d;
        if (!pool) {
            if (cx->cpu_sample_canceled) { cpu_sample_draw_release(cx); cancel_unrecorded_writes(ex); }
            PC_END(cx, prep_bind_start);
            return;
        }
        vkCmdBindDescriptorSets(ex->cb, info->bind_point, info->layout, 2, 1, &pool, 0, NULL);""")
draw = once(draw, "    if (vk_texture_deferred()) return;   // past a parallel group: the op goes again once it is done (vk_exec.c op_again)",
            "    if (cx->cpu_sample_canceled || vk_texture_deferred()) return;   // later replay for an unresolved ordering dependency")
draw = once(draw, "    if (vk_texture_deferred()) return;   // as in op_dispatch",
            "    if (cx->cpu_sample_canceled || vk_texture_deferred()) return;   // as in op_dispatch")
for operation in ("OP_DISPATCH", "OP_DISPATCH_IND"):
    marker = f"    native_dispatch_issued(ex, {operation});"
    draw = once(draw, marker, f"    named_table_issued(ex);\n{marker}")
# Use the established presentation hold and configured cold budget for both set publishers.
start = draw.index("    int backlog = pool_load_backlog();", draw.index("static void pool_sync_entries(VkExec *ex) {"))
end = draw.index("    pool_flush();", start)
loading = draw[start:end]
loading = loading.replace("int backlog = pool_load_backlog();", "int backlog = pool_load_backlog();")
loading = loading.replace("(uint64_t)retry, pool_load_frame0 = PL.frame", "(uint64_t)retry, pool_load_frame0 = frame")
loading = loading.replace("PL.frame - pool_load_frame0 + 1", "frame - pool_load_frame0 + 1")
draw = draw[:start] + "    pool_note_load((uint32_t)retry, PL.frame);\n" + draw[end:]
draw = once(draw, "static int pool_create_budget(void) {",
            "static void pool_note_load(uint32_t retry, uint64_t frame) {\n" +
            loading.replace("retry >= backlog", "retry >= (uint32_t)backlog") +
            "}\n\nstatic int pool_create_budget(void) {")
draw = once(draw, "    int marks_named;", "    int marks_named;\n    uint32_t named_mark_allocations;")
draw = once(draw, "static VkNativeImageHold *named_table_hold(uint32_t entry);",
           "static VkNativeImageHold *named_table_hold(uint32_t entry);\n"
           "static void named_marks_harvest(int index);\n"
           "static void named_marks_destroy(int index, int device_idle);")
draw = once(draw, """    for (int i = 0; i < PL.nsets; i++) {
        vk_texture_publication_release(PL.publication[i]);""",
           """    for (int i = 0; i < PL.nsets; i++) {
        named_marks_destroy(i, 1);
        vk_texture_publication_release(PL.publication[i]);""")
draw = once(draw, "        TextureImagePublication *old = PL.publication[i];",
           "        named_marks_harvest(i);\n        TextureImagePublication *old = PL.publication[i];")
draw = once(draw, """        if (i == keep || !PL.sets[i] || __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) continue;
        vk_texture_publication_release(PL.publication[i]);""",
           """        if (i == keep || !PL.sets[i] || __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) continue;
        named_marks_destroy(i, 0);
        vk_texture_publication_release(PL.publication[i]);""")
draw = once(draw, """    plat_mutex_lock(&pool_mt);
    named_table_compare(&named);""", """    plat_mutex_lock(&pool_mt);
    named_marks_collect();
    named_table_compare(&named);""")
draw = once(draw, "        if (named.cut) named_table_install(ex, index, &named);",
           "        int named_images = named.cut != NULL;\n"
           "        if (named_images) named_table_install(ex, index, &named);")
draw = once(draw, "        uint64_t part = sampler_publication_bind(index, info, ex);",
           "        named_marks_prepare(index, named_images, (uint32_t)info->pool & ((1u << VK_POOL_KINDS) - 1u));\n"
           "        uint64_t part = sampler_publication_bind(index, info, ex);")
draw = once(draw, "    VkCtx *c = vk_ctx();\n    uint64_t done = vk_sync_fence_done();\n    while (PL.rb_n)",
           """    VkCtx *c = vk_ctx();
    if (__atomic_load_n(&PL.named_mark_allocations, __ATOMIC_ACQUIRE)) {
        const VkMemoryBarrier2 marks = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
        const VkDependencyInfo host = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                                     .pMemoryBarriers = &marks};
        vkCmdPipelineBarrier2(ex->cb, &host);
    }
    uint64_t done = vk_sync_fence_done();
    while (PL.rb_n)""")
changed["vk_exec_draw.c"] = draw
sample_draw = read("vk_cpu_sample_draw.inc")
sample_draw = once(sample_draw, "    if (ex->dc) cpu_sample_draw_release(ex->dc);",
    "    if (ex->dc) {\n        named_table_retry_release(ex->dc);\n        cpu_sample_draw_release(ex->dc);\n    }")
sample_draw = once(sample_draw,
    "    // Keep the committed converted reads until the original replay either issues or ends this operation.",
    "    // A named table may defer after the direct descriptors were acquired. Keep the same exact reads\n"
    "    // through that operation's retry, alongside the existing converted-read continuation.")
sample_draw = once(sample_draw, "        if (sample->read.astc_policy) draw->cpu_samples[retained++] = *sample;",
    "        if (sample->read.astc_policy || draw->table_retry) draw->cpu_samples[retained++] = *sample;")
sample_draw = once(sample_draw, 'rt_fatal("vk: replay lost its captured converted texture");',
    'rt_fatal("vk: replay lost its captured CPU texture");')
changed["vk_cpu_sample_draw.inc"] = sample_draw
pipeline = read("vk_pipeline.c")
pipeline = once(pipeline, "                B->pool = 1;", """                // Carry the reflected sampled-image kinds alongside the existing set-2 presence bit.
                // Other callers still use this field as a Boolean.
                B->pool |= 1u << VK_POOL_KINDS;
                if (k == GFX_RES_TEX && r[i].pool != 2 && !(r[i].type & 0x200)) {
                    static const int8_t dim[] = {-1, 0, -1, 1, 2, 3};
                    uint32_t base = r[i].type & 0xff;
                    if (base < sizeof dim && dim[base] >= 0) {
                        int kind = dim[base] * 2 + !!(r[i].type & 0x100) + ((r[i].type & 0x400) ? 8 : 0);
                        B->pool |= 1u << kind;
                    } else B->pool |= 1u << (VK_POOL_KINDS + 1);
                } else if (r[i].pool != 2) B->pool |= 1u << (VK_POOL_KINDS + 1);""")
changed["vk_pipeline.c"] = pipeline
sampler_draw = read("vk_sampler_publication_draw.inc")
sampler_draw = once(sampler_draw, "static void sampler_publication_bind(", "static uint64_t sampler_publication_bind(")
sampler_draw = once(sampler_draw, "}\n\nstatic void sampler_publication_issued(", "    return part;\n}\n\nstatic void sampler_publication_issued(")
changed["vk_sampler_publication_draw.inc"] = sampler_draw
registry = read("resource_core_registry.c")
if "RcRegistryResult rc_registry_retire_registration(" not in registry:
    retirement = (here / "retire_registration.inc").read_text(encoding="utf-8").strip()
    anchor = "typedef struct { uint64_t object, end; int gone; } Finalize;"
    changed["resource_core_registry.c"] = once(registry, anchor, retirement + "\n\n" + anchor)

for name in ("nvn_texture_pool_publication.h", "nvn_texture_pool_publication.inc", "texture_pool_registration.h",
             "texture_table_members.inc", "texture_table_sample.inc", "vk_texture_table.h",
             "texture_table_draw.inc", "texture_table_watch.h", "texture_table_marks.inc"):
    changed[name] = (here / name).read_text(encoding="utf-8")
for name, code in changed.items():
    (out / name).write_text(code, encoding="utf-8", newline="")
(out.parent / "source-inputs.json").write_text(json.dumps({"source": str(baseline), "parent": proof["sha256"], "inputs": inputs,
    "outputs": {"runtime/" + name: sha256(code.encode()).hexdigest() for name, code in changed.items()}}, indent=2) + "\n")
