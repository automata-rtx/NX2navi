from pathlib import Path
import json
from textwrap import dedent

root = Path(__file__).resolve().parent
base = root / "baseline/runtime"
lane = root / "lane/runtime"
changed = set()

def load(name):
    p = lane / name if name in changed else base / name
    return p.read_text(encoding="utf-8")

def write(name, source):
    (lane / name).write_text(source, encoding="utf-8", newline="")
    changed.add(name)

def one(name, old, new):
    s = load(name)
    count = s.count(old)
    if count != 1:
        raise SystemExit(f"{name} anchor count {count}: {old[:120]!r}")
    write(name, s.replace(old, new, 1))

def all_of(name, old, new, count):
    s = load(name)
    if s.count(old) != count:
        raise SystemExit(f"{name} expected {count} anchors: {old[:120]!r}")
    write(name, s.replace(old, new))

obj = "nvn_api_obj.c"
cmd = "nvn_api_cmd.c"
plan = "nvn_parent_plan.h"
exe = "vk_exec.c"
draw = "vk_exec_draw.c"
tex = "vk_texture.c"
uses = "vk_texture_uses.h"
observer = "vk_sampler_pool_observer_draw.inc"

one(obj, "// void nvnSamplerPoolFinalize", "// void nvnSamplerPoolFinalize")
one(obj, "// NVNboolean nvnSamplerPoolInitialize", '#include "nvn_sampler_publication.inc"\n\n// NVNboolean nvnSamplerPoolInitialize')
one(obj, "    *(dpool_t *)arg_p(c, 0) = (dpool_t){arg_p(c, 1), (int64_t)arg_x(c, 2), (int32_t)arg_x(c, 3)};\n    sampler_pool_observer_init",
    "    dpool_t desc = {arg_p(c, 1), (int64_t)arg_x(c, 2), (int32_t)arg_x(c, 3)};\n"
    "    if (!nvn_sampler_publication_open(arg_p(c, 0), desc)) { ret_x(c, 0); return; }\n    sampler_pool_observer_init")
one(obj, "NVN_API(nvnSamplerPoolFinalize) { sampler_pool_observer_fini(arg_p(c, 0)); }", dedent("""\
    NVN_API(nvnSamplerPoolFinalize) {
        nvn_sampler_publication_close(arg_p(c, 0));
        sampler_pool_observer_fini(arg_p(c, 0));
    }"""))
one(obj, "    gfx_backend()->sampler_register(slot, &((const samp_t *)arg_p(c, 2))->p);",
    "    const samp_par *state = &((const samp_t *)arg_p(c, 2))->p;\n"
    "    nvn_sampler_publication_register(pool, slot, state);\n"
    "    gfx_backend()->sampler_register(slot, state);")

one(cmd, "#define PIN_OPS (1ull << OP_SET_RT", '#include "nvn_sampler_publication.h"\n\n#define PIN_OPS (1ull << OP_SET_SAMP_POOL | 1ull << OP_SET_RT')
one(cmd, "// Counts (delta 1) or uncounts", dedent("""\
    static unsigned command_resource_ref(uint32_t op, const void *payload, int delta, uint64_t now) {
        if (op == OP_SET_SAMP_POOL) {
            const dpool_t *token = ((const p_set_pool *)payload)->pool;
            nvn_sampler_publication_ref(token, delta);
            return nvn_sampler_publication_token(token);
        }
        const tex_t *pins[9];
        int count = op_pins(op, payload, pins);
        for (int i = 0; i < count; i++) pin_ref(pins[i], delta, now);
        return (unsigned)count;
    }

    // Counts (delta 1) or uncounts"""))
all_of(cmd, "        const tex_t *p[9];\n        int k = op_pins(h->op, nvn_op_payload(h), p);\n        for (int i = 0; i < k; i++) pin_ref(p[i], delta, now);\n        n += (uint32_t)k;",
       "        n += command_resource_ref(h->op, nvn_op_payload(h), delta, now);", 2)
one(cmd, "        const tex_t *pinned[9];\n        int pinop = h.op < 64 && (PIN_OPS >> h.op & 1);\n        int k = pinop ? op_pins(h.op, p + at + 8, pinned) : 0;\n        for (int i = 0; i < k; i++) pin_ref(pinned[i], 1, 0);\n        pins_named += (uint64_t)k;",
    "        int pinop = h.op < 64 && (PIN_OPS >> h.op & 1);\n"
    "        if (pinop) pins_named += command_resource_ref(h.op, p + at + 8, 1, 0);")
one(plan, "        const tex_t *pins_here[9];\n        int k = op_pins(h->op, nvn_op_payload(h), pins_here);\n        for (int j = 0; j < k; j++) pin_ref(pins_here[j], 1, 0);\n        named += k;",
    "        named += command_resource_ref(h->op, nvn_op_payload(h), 1, 0);")
one(cmd, "*reader = pf && pf->nexec && bytes >= PLAN_CHILD_MIN + 2 * sizeof(op_hdr) ? pf : NULL;", "*reader = pf;")
one(cmd, "// ---------- CommandBuffer: object and memory", dedent("""\
    enum { CMD_RECORDING = 1, CMD_RECORDING_SAMPLER = 2 };

    static void cmd_sampler_drop(cmd_t *o) {
        if (o->recording & CMD_RECORDING_SAMPLER)
            nvn_sampler_publication_stream((const op_hdr *)o->seg, o->cur, -1);
    }

    static void cmd_sampler_copy(cmd_t *o, const copy_prefix *copy, size_t bytes) {
        if (!copy->pins) return;
        const uint8_t *commands = (const uint8_t *)(copy + 1);
        if (!copy->indexed) {
            o->recording |= CMD_RECORDING_SAMPLER;
            nvn_sampler_publication_stream((const op_hdr *)commands, commands + bytes, 1);
            return;
        }
        const size_t *offsets = copy_offsets(copy) + copy->nuniform + copy->ndeferred;
        for (size_t i = 0; i < copy->npinops; i++) {
            const op_hdr *h = (const op_hdr *)(commands + offsets[i]);
            if (h->op != OP_SET_SAMP_POOL) continue;
            const dpool_t *token = ((const p_set_pool *)nvn_op_payload(h))->pool;
            nvn_sampler_publication_ref(token, 1);
            o->recording |= CMD_RECORDING_SAMPLER;
        }
    }

    // ---------- CommandBuffer: object and memory"""))
one(cmd, "    memset(o, 0, sizeof *o);\n    o->magic = CMD_MAGIC;", "    if (o->magic == CMD_MAGIC) cmd_sampler_drop(o);\n    memset(o, 0, sizeof *o);\n    o->magic = CMD_MAGIC;")
one(cmd, "    pool_put(o->seg, (size_t)(o->end - o->seg));\n    o->seg", "    cmd_sampler_drop(o);\n    o->recording = 0;\n    pool_put(o->seg, (size_t)(o->end - o->seg));\n    o->seg")
one(cmd, "    o->recording = 1;\n    o->cur = o->seg;", "    cmd_sampler_drop(o);\n    o->recording = CMD_RECORDING;\n    o->cur = o->seg;")
one(cmd, "    o->recording = 0;\n    uint8_t *copy = finish_copy(o);", "    uint8_t *copy = finish_copy(o);\n    cmd_sampler_drop(o);\n    o->recording = 0;")
one(cmd, "    if (bytes <= 16) return;\n    size_t body", "    if (bytes <= 16) { plan_drop_readers(&reader, 1); return; }\n    size_t body")
one(cmd, "    if (reader) plan_note_child(o, handle, reader->made_at, body);",
    "    if (reader->nexec && bytes >= PLAN_CHILD_MIN + 2 * sizeof(op_hdr)) plan_note_child(o, handle, reader->made_at, body);\n"
    "    cmd_sampler_copy(o, reader, (size_t)bytes);")
one(cmd, "NVN_API(nvnCommandBufferSetSamplerPool) { REC(cmd_of(c), OP_SET_SAMP_POOL, p_set_pool)->pool = arg_p(c, 1); }",
    dedent("""\
    NVN_API(nvnCommandBufferSetSamplerPool) {
        cmd_t *o = cmd_of(c);
        p_set_pool *set = REC(o, OP_SET_SAMP_POOL, p_set_pool);
        const dpool_t *token = nvn_sampler_publication_record(arg_p(c, 1));
        set->pool = token;
        if (nvn_sampler_publication_token(token)) o->recording |= CMD_RECORDING_SAMPLER;
    }"""))

one(exe, "static VkExec X;", '#include "nvn_sampler_publication.h"\n\nstatic VkExec X;')
one(exe, "    case OP_SET_SAMP_POOL: ex->samp_pool = ((const p_set_pool *)a)->pool; break;",
    dedent("""\
    case OP_SET_SAMP_POOL: {
        const dpool_t *token = ((const p_set_pool *)a)->pool;
        if (ex->samp_pool != token) {
            nvn_sampler_publication_ref(token, 1);
            nvn_sampler_publication_ref(ex->samp_pool, -1);
            ex->samp_pool = token;
        }
        break;
    }""").replace("\n", "\n    ").rstrip().join(["    ", ""]))
one(exe, "    memcpy(&c->ex, ex, sizeof *ex);", "    memcpy(&c->ex, ex, sizeof *ex);\n    nvn_sampler_publication_ref(c->ex.samp_pool, 1);")
one(exe, "    c->cb = ex->cb, c->recorded = ex->recorded;", "    nvn_sampler_publication_ref(ex->samp_pool, -1);\n    ex->samp_pool = NULL;\n    c->cb = ex->cb, c->recorded = ex->recorded;")
one(exe, "        memcpy(copy, (const void *)(uintptr_t)h[k], bytes);", "        memcpy(copy, (const void *)(uintptr_t)h[k], bytes);\n        nvn_sampler_publication_stream((const op_hdr *)copy, NULL, 1);")
one(exe, "static void cont_free(Cont *c) {\n    for (int k = 0; k < c->n; k++) free((void *)(uintptr_t)c->h[k]);",
    dedent("""\
    static const dpool_t *cont_sampler(const uint8_t *state) {
        const dpool_t *token;
        memcpy(&token, state + offsetof(VkExec, samp_pool) - ST_LO, sizeof token);
        return token;
    }

    static void cont_free(Cont *c) {
        if (c->has_st) nvn_sampler_publication_ref(cont_sampler(c->st), -1);
        for (int k = 0; k < c->n; k++) {
            nvn_sampler_publication_stream((const op_hdr *)(uintptr_t)c->h[k], NULL, -1);
            free((void *)(uintptr_t)c->h[k]);
        }"""))
one(exe, "            memcpy(mine, (uint8_t *)ex + ST_LO, ST_HI - ST_LO);",
    "            memcpy(mine, (uint8_t *)ex + ST_LO, ST_HI - ST_LO);\n"
    "            nvn_sampler_publication_ref(ex->samp_pool, 1);")
one(exe, "                    memcpy(c->st, (uint8_t *)ex + ST_LO, ST_HI - ST_LO);",
    "                    if (c->has_st) nvn_sampler_publication_ref(cont_sampler(c->st), -1);\n"
    "                    memcpy(c->st, (uint8_t *)ex + ST_LO, ST_HI - ST_LO);\n"
    "                    nvn_sampler_publication_ref(ex->samp_pool, 1);")
one(exe, "                c->has_st = 0;", "                if (c->has_st) nvn_sampler_publication_ref(cont_sampler(c->st), -1);\n                c->has_st = 0;")
one(exe, "            memcpy((uint8_t *)ex + ST_LO, mine, ST_HI - ST_LO);",
    "            nvn_sampler_publication_ref(ex->samp_pool, -1);\n"
    "            memcpy((uint8_t *)ex + ST_LO, mine, ST_HI - ST_LO);")
one(observer, ".original = ex->samp_pool,", ".original = nvn_sampler_publication_original(ex->samp_pool),")
one(observer, "draw->original != ex->samp_pool", "draw->original != nvn_sampler_publication_original(ex->samp_pool)")
one(tex, "static float dlss_bias;", "static float dlss_bias;\nstatic uint64_t sampler_policy_revision = 1;")
s = load(tex)
bias_begin = s.index("void vk_sampler_dlss_bias")
bias_end = s.index("// Caller holds the lock.\nstatic VkSampler sampler_for", bias_begin)
policies = s[bias_begin:bias_end]
assert policies.count("        samp_gen++;") == 2
write(tex, s[:bias_begin] + policies.replace("        samp_gen++;", "        samp_gen++;\n"
      '        if (!++sampler_policy_revision) rt_fatal("vk: sampler policy revision exhausted");') + s[bias_end:])
one(tex, "// Caller holds the lock.\nstatic VkSampler sampler_for", dedent("""\
    #include "vk_sampler_publication.h"

    VkSamplerPublicationPolicy vk_sampler_publication_policy_locked(void) {
        sampler_features(vk_ctx());
        return (VkSamplerPublicationPolicy){sampler_policy_revision, dlss_bias, sf.aniso};
    }

    // The adjusted key makes the native sampler independent of later tuning changes.
    static VkSampler sampler_for_policy(VkCtx *c, const samp_par *s, float bias, float aniso) {
        samp_par k = *s;
        if (bias != 0 && dlss_biased(&k)) k.lod_bias += bias;
        if (!k.cmp_mode && k.max_anisotropy_PLACEHOLDER) k.aniso = aniso;
        VkSampler v = (VkSampler)nvn_hm_get(&samplers, &k);
        if (!v) {
            v = make_sampler(c, &k);
            nvn_hm_put(&samplers, &k, (void *)v);
        }
        return v;
    }

    VkSampler vk_sampler_publication_cell_locked(const NvnSamplerCell *cell, VkSamplerPublicationPolicy policy) {
        return cell->present ? sampler_for_policy(vk_ctx(), &cell->state, policy.lod_bias, policy.aniso) : VK_NULL_HANDLE;
    }

    // Caller holds the lock.
    static VkSampler sampler_for"""))
s = load(tex)
a = s.index("static VkSampler sampler_for(VkCtx *c, const samp_par *s) {")
b = s.index("\nVkSampler vk_sampler_for", a)
s = s[:a] + dedent("""\
    static VkSampler sampler_for(VkCtx *c, const samp_par *s) {
        sampler_features(c);
        return sampler_for_policy(c, s, dlss_bias, sf.aniso);
    }
    """) + s[b:]
policy_a = s.index("static int aniso_raised")
policy_b = s.index("\n}", policy_a) + 2
predicate = s[policy_a:policy_b]
assert "sf.aniso" in predicate
s = s[:policy_a] + s[policy_b:]
# Reuse the exact original anisotropy qualification with the captured setting.
predicate = predicate.replace("aniso_raised(const samp_par *d)", "aniso_raised(const samp_par *d, float aniso)").replace("sf.aniso", "aniso")
s = s.replace("static VkSampler sampler_for_policy(", predicate + "\n\nstatic VkSampler sampler_for_policy(")
s = s.replace("!k.cmp_mode && k.max_anisotropy_PLACEHOLDER", "aniso_raised(&k, aniso)")
# Native feature setup and authored lookup already precede the use-batch implementation.
one_before_use = '#include "vk_texture_uses.h"'
assert s.count(one_before_use) == 1
s = s.replace('#include "vk_sampler_publication.h"\n\n', '', 1)
s = s.replace(one_before_use, '#include "vk_sampler_publication.h"\n' + one_before_use)
write(tex, s)

one(uses, "struct TextureUseBatch {", dedent("""\
    typedef struct TextureSamplerUse {
        VkSamplerSetLease *lease;
        struct TextureSamplerUse *next;
    } TextureSamplerUse;

    struct TextureUseBatch {"""))
one(uses, "    TextureNativeUse *native;", "    TextureNativeUse *native;\n    TextureSamplerUse *samplers;")
one(uses, "static void texture_native_uses_release(TextureUseBatch *batch) {",
    dedent("""\
    // One hold per physical generation in the exact recorder part. Queue completion and known-unhanded
    // cancellation settle it via the same part that owns ordinary image uses.
    uint64_t vk_sampler_publication_use(VkSamplerSetLease *lease) {
        lock();
        TextureUseBatch *batch = texture_use_active(vk_exec_recording_fence(), 1);
        if (!batch) rt_fatal("vk: sampler set used outside an active recording");
        TextureSamplerUse *use = batch->samplers;
        while (use && use->lease != lease) use = use->next;
        if (!use) {
            use = malloc(sizeof *use);
            if (!use) rt_fatal("vk: out of memory for sampler set recording use");
            *use = (TextureSamplerUse){lease, batch->samplers};
            batch->samplers = use;
            __atomic_add_fetch(&lease->users, 1, __ATOMIC_RELEASE);
        }
        uint64_t part = batch->id;
        unlock();
        return part;
    }

    static void texture_native_uses_release(TextureUseBatch *batch) {
        for (TextureSamplerUse *use = batch->samplers; use;) {
            TextureSamplerUse *next = use->next;
            __atomic_sub_fetch(&use->lease->users, 1, __ATOMIC_ACQ_REL);
            free(use);
            use = next;
        }"""))

one(draw, '#include "vk_sampler_pool_observer_draw.inc"', '#include "vk_sampler_publication.h"\n'
    '#include "vk_sampler_pool_observer_draw.inc"\n#include "vk_sampler_publication_draw.inc"')
one(draw, "    VkSampler *samp;                   // [id]\n", "")
one(draw, "    PL.samp = calloc(VK_POOL_SAMP, sizeof *PL.samp);\n", "")
one(draw, " || !PL.samp ||", " ||")
one(draw, "    } else if (id < VK_POOL_SAMP && PL.samp[id]) {\n        pool_write_to(set, binding, id, VK_NULL_HANDLE, PL.samp[id]);\n", "")
one(draw, "static int pool_take_set(VkExec *ex, uint64_t *from) {", "static int pool_take_set(VkExec *ex, uint64_t *from, int index) {")
one(draw, "    if (!PL.set_rebuild[PL.cur] && PL.cur_fence == ex->fence && (!PL.sealed || pool_current())) return 0;\n"
    "    int i = (PL.cur + 1) % PL.nsets;\n"
    "    if (PL.nsets > 1) {\n        const GfxBackend *b = gfx_backend();\n"
    "        if (b->fence_done() < PL.set_fence[i]) PL.waits++, b->fence_wait(PL.set_fence[i], UINT64_MAX);\n    }",
    "    if (index == PL.cur && !PL.set_rebuild[PL.cur] && PL.cur_fence == ex->fence) return 0;\n    int i = index;")
one(draw, "    if (PL.nsets < 2 || PL.set_fence[(PL.cur + 1) % PL.nsets] == fence) return 0;",
    "    if (PL.nsets < 2) return 0;\n"
    "    int free = 0;\n"
    "    for (int i = 0; i < PL.nsets; i++)\n"
    "        if (i != PL.cur && PL.set_fence[i] != fence) free = 1;\n"
    "    if (!free) return 0;")
one(draw, "VK_POOL_KINDS * VK_POOL_TEX + VK_POOL_SAMP; e++) pool_entry_to", "VK_POOL_KINDS * VK_POOL_TEX; e++) pool_entry_to")
one(draw, "    if (PL.set_fence[i] > completed || PL.set_fence[i] >= incoming_fence) { again = 1; continue; }",
    "    if (__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE) ||\n"
    "            (PL.set_fence[i] <= completed && PL.set_fence[i] >= incoming_fence)) { again = 1; continue; }")
one(draw, "static void pool_sync(VkExec *ex);", "static void pool_sync(VkExec *ex, int index);")
s = load(draw)
a = s.index("static VkDescriptorSet pool_sync_draw_resolve")
b = s.index("static int mesh_ring_make", a)
s = s[:a] + dedent("""\
    static int pool_group_set_current(uint64_t fence);

    // Capture the original authored version and the effective sampler policy at the real binding. Held
    // descriptor sets are immutable on the sampler side, including while a worker or held queue part is open.
    static VkDescriptorSet pool_sync_draw(VkExec *ex, const VkPipeInfo *info) {
        plat_mutex_lock(&pool_mt);
        if (!PL.layout) vk_pool_set_layout();
        vk_texture_lock();
        SamplerSelection wanted = {
            .authored = nvn_sampler_publication_capture(ex->samp_pool),
            .policy = vk_sampler_publication_policy_locked(),
            .compatibility_generation = vk_sampler_gen(),
        };
        vk_texture_unlock();
        for (;;) {
            int index = PL.cur;
            int same = PL.cur_fence == ex->fence && !PL.set_rebuild[index];
            int matching = sampler_publication_match(index, &wanted);
            if (!same || (PL.sealed && (!matching || !pool_current())) ||
                    (!matching && __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE))) {
                index = -1;
                uint64_t wait = 0;
                for (int step = 1; step <= PL.nsets; step++) {
                    int i = (PL.cur + step) % PL.nsets;
                    uint64_t prior = PL.set_fence[i];
                    if (!__atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) {
                        index = i;
                        break;
                    }
                    if (prior < ex->fence && (!wait || prior < wait)) wait = prior;
                }
                if (index < 0) {
                    PL.waits++;
                    plat_mutex_unlock(&pool_mt);
                    if (!wait || !vk_sync_fence_wait(wait, UINT64_MAX))
                        rt_fatal("vk: sampler descriptor publications exhausted by the active recording");
                    uint64_t upload_submitted, upload_completed;
                    vk_upload_progress(&upload_submitted, &upload_completed);
                    vk_texture_uses_complete(wait, upload_completed);
                    plat_mutex_lock(&pool_mt);
                    continue;
                }
            }
            if (index != PL.cur || !pool_group_set_current(ex->fence)) pool_sync(ex, index);
            if (!PL.publication[index]) rt_fatal("vk: bindless set has no image publication");
            vk_texture_publication_use(PL.publication[index]);
            vk_texture_lock();
            sampler_publication_put(index, &wanted, info, ex);
            vk_texture_unlock();
            sampler_pool_observer_bind(ex, index, PL.sets[index]);
            VkDescriptorSet set = PL.sets[index];
            nvn_sampler_authored_release(wanted.authored);
            plat_mutex_unlock(&pool_mt);
            return set;
        }
    }

    """) + s[b:]
write(draw, s)
one(draw, "            } else pool_sync(ex);", "            } else pool_sync(ex, PL.cur);")
one(draw, "static void pool_sync(VkExec *ex) {", "static void pool_sync(VkExec *ex, int index) {")
one(draw, "pool_take_set(ex, &from)", "pool_take_set(ex, &from, index)")
one(draw, "        for (uint32_t id = 0; id < VK_POOL_SAMP; id++) PL.samp[id] = Z.samp, pool_write(VK_POOL_KINDS, id, VK_NULL_HANDLE, Z.samp);\n", "")
one(draw, dedent("""\
    if (sg != PL.sgen) {
        int ns = vk_sampler_slot_count_locked();
        for (int id = 0; id < VK_POOL_SAMP; id++) {
            VkSampler s = id < ns ? vk_sampler_by_id_locked(id) : VK_NULL_HANDLE;
            if (!s) s = Z.samp;
            if (s != PL.samp[id]) PL.samp[id] = s, pool_write(VK_POOL_KINDS, (uint32_t)id, VK_NULL_HANDLE, s);
        }
    }
    """).replace("\n", "\n    ").rstrip().join(["    ", "\n"]), "")
one(draw, "        VkDescriptorSet pool = pool_sync_draw(ex);", "        VkDescriptorSet pool = pool_sync_draw(ex, info);")
all_of(draw, "    sampler_pool_observer_issued(ex);", "    sampler_publication_issued(ex);\n    sampler_pool_observer_issued(ex);", 8)
one(draw, "void vk_exec_draw_shutdown(void) {", "static void sampler_publication_shutdown(void);\n\n"
    "void vk_exec_draw_shutdown(void) {\n    sampler_publication_shutdown();")

private = ["nvn_sampler_publication.h", "nvn_sampler_publication.inc",
           "vk_sampler_publication.h", "vk_sampler_publication_draw.inc"]
(root / "lane.json").write_text(json.dumps({
    "files": [f"runtime/{name}" for name in sorted(changed | set(private))],
    "layout_changes": False,
}, indent=2) + "\n", encoding="utf-8")
one(draw, "        sampler_publication_put(index, &wanted, info, ex);\n        vk_texture_unlock();",
    "        sampler_publication_install(index, &wanted);\n        vk_texture_unlock();\n"
    "        sampler_publication_bind(index, info, ex);")
one(tex, "static uint64_t sampler_policy_revision = 1;", dedent("""\
    static uint64_t sampler_policy_revision = 1;

    int vk_sampler_publication_trace(void) {
        static int flag;
        int state = __atomic_load_n(&flag, __ATOMIC_RELAXED);
        if (state) return state > 0;
        int enabled = rt_knob("SAMPLER_PUBLICATION_TRACE", "0") != 0;
        __atomic_store_n(&flag, enabled ? 1 : -1, __ATOMIC_RELAXED);
        return enabled;
    }"""))
one(uses, "        __atomic_sub_fetch(&use->lease->users, 1, __ATOMIC_ACQ_REL);", dedent("""\
    if (vk_sampler_publication_trace()) {
        static uint32_t traced;
        if (traced++ < 256) {
            uint32_t state = __atomic_load_n(&batch->handover, __ATOMIC_ACQUIRE);
            rt_log("resource-core sampler-pool retire set_gen=%llu scene=%llu part=%llu disposition=%s",
                (unsigned long long)use->lease->generation, (unsigned long long)batch->fence,
                (unsigned long long)batch->id, state == TEXTURE_BATCH_HANDED ? "completed" : "canceled");
        }
    }
    __atomic_sub_fetch(&use->lease->users, 1, __ATOMIC_ACQ_REL);""").replace("\n", "\n        ").join(["        ", ""]))
one(exe, "    int has_st;             // st holds",
    "    const dpool_t *stopped_sampler;\n    int stopped_sampler_valid;\n    int has_st;             // st holds")
one(exe, "static void cont_free(Cont *c) {\n    if (c->has_st)",
    "static void cont_free(Cont *c) {\n    nvn_sampler_publication_ref(c->stopped_sampler, -1);\n    if (c->has_st)")
one(exe, "            if (c->has_st) st_swap(ex, c->st);",
    "            if (c->has_st) st_swap(ex, c->st);\n"
    "            else if (c->stopped_sampler_valid) {\n"
    "                nvn_sampler_publication_ref(c->stopped_sampler, 1);\n"
    "                nvn_sampler_publication_ref(ex->samp_pool, -1);\n"
    "                ex->samp_pool = c->stopped_sampler;\n"
    "            }")
one(exe, "            cont_push(slot, cont_new(handles, n, i, stop));   // the rest of this submission waits for its signal",
    "            Cont *cont = cont_new(handles, n, i, stop);\n"
    "            cont->stopped_sampler = ex->samp_pool;\n"
    "            cont->stopped_sampler_valid = 1;\n"
    "            nvn_sampler_publication_ref(cont->stopped_sampler, 1);\n"
    "            cont_push(slot, cont);   // the rest of this submission waits for its signal")
one(draw, "#define POOL_SETS VK_POOL_SETS", "#define POOL_SETS 32   // publication_updates has one bit per regular or overflow set")
one(draw, "    VkDescriptorSet sets[POOL_SETS];", "    VkDescriptorSet sets[POOL_SETS];\n    VkDescriptorPool overflow[POOL_SETS];")
one(draw, "    int nsets, cur, all;", "    int nsets, regular_sets, cur, all;")
s = load(draw)
a = s.index("    VkDescriptorPoolSize ps[3] =")
b = s.index("    if (!PL.nsets) rt_fatal", a)
s = s[:a] + dedent("""\
    // The regular ring is allocated up front. Additional tables are attempted only when the live scene itself
    // holds every regular table and no older disposition can free one.
    for (int n = VK_POOL_SETS; n >= 1 && !PL.nsets; n--)
        if (pool_alloc_sets(l, n, marks, &PL.dpool, PL.sets) == VK_SUCCESS) PL.nsets = n;
    PL.regular_sets = PL.nsets;
    """).replace("\n", "\n    ").rstrip().join(["    ", "\n"]) + s[b:]
a = s.index("static VkDescriptorSetLayout pool_layout_make(void)")
s = s[:a] + dedent("""\
    static VkResult pool_alloc_sets(VkDescriptorSetLayout layout, int count, int marks,
                                    VkDescriptorPool *pool, VkDescriptorSet *sets) {
        VkDevice device = vk_ctx()->device;
        VkDescriptorPoolSize sizes[] = {
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_POOL_KINDS * VK_POOL_TEX * (uint32_t)count},
            {VK_DESCRIPTOR_TYPE_SAMPLER, VK_POOL_SAMP * (uint32_t)count},
            {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, (uint32_t)count},
        };
        VkDescriptorPoolCreateInfo create = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .flags = PL.uab ? VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT : 0,
            .maxSets = (uint32_t)count, .poolSizeCount = marks ? 3u : 2u, .pPoolSizes = sizes};
        VkResult result = vkCreateDescriptorPool(device, &create, NULL, pool);
        if (result != VK_SUCCESS) return result;
        VkDescriptorSetLayout layouts[VK_POOL_SETS];
        for (int i = 0; i < count; i++) layouts[i] = layout;
        VkDescriptorSetAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = *pool, .descriptorSetCount = (uint32_t)count, .pSetLayouts = layouts};
        result = vkAllocateDescriptorSets(device, &alloc, sets);
        if (result != VK_SUCCESS) {
            vkDestroyDescriptorPool(device, *pool, NULL);
            *pool = VK_NULL_HANDLE;
        }
        return result;
    }

    """) + s[a:]
write(draw, s)
one(draw, "static void pool_marks_make(void);", "static void pool_marks_make(void);\nstatic void pool_mark_set(VkDescriptorSet set);")
one(draw, "    VkDescriptorBufferInfo di = {PL.marks, 0, VK_WHOLE_SIZE};\n    for (int i = 0; i < PL.nsets; i++) {\n"
    "        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = PL.sets[i],\n"
    "                                  .dstBinding = VK_POOL_MARK_BINDING, .descriptorCount = 1,\n"
    "                                  .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &di};\n"
    "        vkUpdateDescriptorSets(c->device, 1, &w, 0, NULL);\n    }",
    "    for (int i = 0; i < PL.nsets; i++) pool_mark_set(PL.sets[i]);")
one(draw, "static void pool_marks_release(VkCtx *c) {", dedent("""\
    static void pool_mark_set(VkDescriptorSet set) {
        if (!PL.marks) return;
        VkDescriptorBufferInfo buffer = {PL.marks, 0, VK_WHOLE_SIZE};
        VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
            .dstBinding = VK_POOL_MARK_BINDING, .descriptorCount = 1,
            .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &buffer};
        vkUpdateDescriptorSets(vk_ctx()->device, 1, &w, 0, NULL);
    }

    static void pool_marks_release(VkCtx *c) {"""))
one(draw, "static int pool_group_set_current(uint64_t fence);", dedent("""\
    static int pool_group_set_current(uint64_t fence);

    static int sampler_overflow_admit(void) {
        int index = PL.regular_sets;
        while (index < PL.nsets && PL.sets[index]) index++;
        if (index == POOL_SETS) rt_fatal("vk: all %d sampler descriptor publications are held by this recording", POOL_SETS);
        VkResult r = pool_alloc_sets(PL.layout, 1, PL.marks != VK_NULL_HANDLE, &PL.overflow[index], &PL.sets[index]);
        if (r != VK_SUCCESS) rt_fatal("vk: sampler descriptor overflow allocation failed (%d)", (int)r);
        if (index == PL.nsets) PL.nsets++;
        PL.set_rebuild[index] = 1;
        pool_mark_set(PL.sets[index]);
        return index;
    }

    static void sampler_overflow_collect(int keep) {
        for (int i = PL.regular_sets; i < PL.nsets; i++) {
            if (i == keep || !PL.sets[i] || __atomic_load_n(&sampler_sets[i].lease.users, __ATOMIC_ACQUIRE)) continue;
            vk_texture_publication_release(PL.publication[i]);
            PL.publication[i] = NULL;
            vkDestroyDescriptorPool(vk_ctx()->device, PL.overflow[i], NULL);
            PL.overflow[i] = VK_NULL_HANDLE;
            PL.sets[i] = VK_NULL_HANDLE;
            PL.set_fence[i] = PL.set_synced[i] = 0;
            sampler_publication_reset(i);
        }
        while (PL.nsets > PL.regular_sets && !PL.sets[PL.nsets - 1]) PL.nsets--;
    }"""))
one(draw, "                uint64_t prior = PL.set_fence[i];", "                if (!PL.sets[i]) continue;\n                uint64_t prior = PL.set_fence[i];")
one(draw, "            if (index < 0) {\n                PL.waits++;",
    "            if (index < 0 && !wait) index = sampler_overflow_admit();\n"
    "            if (index < 0) {\n                PL.waits++;")
one(draw, "                if (!wait || !vk_sync_fence_wait(wait, UINT64_MAX))\n"
    '                    rt_fatal("vk: sampler descriptor publications exhausted by the active recording");',
    "                if (!vk_sync_fence_wait(wait, UINT64_MAX))\n"
    '                    rt_fatal("vk: sampler descriptor retirement wait was not handed");')
one(draw, "        nvn_sampler_authored_release(wanted.authored);\n        plat_mutex_unlock(&pool_mt);",
    "        nvn_sampler_authored_release(wanted.authored);\n"
    "        sampler_overflow_collect(index);\n        plat_mutex_unlock(&pool_mt);")
one(draw, "    if (index == PL.cur && !PL.set_rebuild[PL.cur] && PL.cur_fence == ex->fence) return 0;",
    "    if (index == PL.cur && !PL.set_rebuild[PL.cur] && PL.cur_fence == ex->fence &&\n"
    "            (!PL.sealed || pool_current())) return 0;")
one(draw, "        if (i != PL.cur && PL.set_fence[i] != fence) free = 1;",
    "        if (i != PL.cur && PL.sets[i] && PL.set_fence[i] != fence) free = 1;")
one(draw, "                if (prior < ex->fence && (!wait || prior < wait)) wait = prior;",
    "                if (prior < ex->fence && prior <= vk_sync_issued() && (!wait || prior < wait)) wait = prior;")
s = load(draw)
a = s.index("    vk_texture_lock();\n    SamplerSelection wanted")
b = s.index("    for (;;) {", a)
write(draw, s[:a] + "    SamplerSelection wanted = sampler_publication_capture(ex, info);\n" + s[b:])
one(draw, "        vk_texture_publication_use(PL.publication[index]);\n"
    "        vk_texture_lock();\n        sampler_publication_install(index, &wanted);\n        vk_texture_unlock();\n"
    "        sampler_publication_bind(index, info, ex);",
    "        if (!sampler_publication_match(index, &wanted)) {\n"
    "            vk_texture_lock();\n            sampler_publication_install(index, &wanted);\n            vk_texture_unlock();\n"
    "        }\n        sampler_publication_bind(index, info, ex);")
one(draw, "        nvn_sampler_authored_release(wanted.authored);",
    "        nvn_sampler_authored_release(wanted.authored);\n"
    "        sampler_compatibility_release(wanted.compatibility);")
one(uses, "uint64_t vk_sampler_publication_use(VkSamplerSetLease *lease) {\n    lock();",
    "static uint64_t texture_sampler_publication_use_locked(VkSamplerSetLease *lease) {")
one(uses, "    uint64_t part = batch->id;\n    unlock();\n    return part;",
    "    return batch->id;")
one(uses, "void vk_texture_publication_use(TextureImagePublication *publication) {", dedent("""\
    uint64_t vk_sampler_publication_use(TextureImagePublication *images, VkSamplerSetLease *lease) {
        lock();
        texture_publication_use_locked(images);
        uint64_t part = texture_sampler_publication_use_locked(lease);
        unlock();
        return part;
    }

    void vk_texture_publication_use(TextureImagePublication *publication) {"""))
one(draw, "typedef struct DrawCtx {", dedent("""\
    #include "vk_sampler_publication.h"

    typedef struct {
        uint32_t generation, refs;
        VkSampler cells[VK_POOL_SAMP];
    } SamplerCompatibility;
    typedef struct {
        NvnSamplerAuthored *authored;
        SamplerCompatibility *compatibility;
        VkSamplerPublicationPolicy policy;
    } SamplerSelection;
    typedef struct {
        const VkExec *exec;
        RcRegistryPosition position;
        NvnSamplerAuthored *authored;
        VkSamplerPublicationPolicy policy;
    } SamplerPending;
    typedef struct {
        const VkExec *exec;
        RcRegistryPosition position;
        const dpool_t *original;
        VkDescriptorSet set;
        uint64_t pool_id, version, policy, generation, part;
        uint32_t index, count, populated;
    } SamplerIssued;

    typedef struct DrawCtx {
        SamplerPending sampler_pending;
        SamplerIssued sampler_issue;"""))
one(draw, '#include "vk_sampler_publication.h"\n#include "vk_sampler_pool_observer_draw.inc"',
    '#include "vk_sampler_pool_observer_draw.inc"')
one(draw, "void vk_exec_draw_prepared_stats_flush(VkExec *ex) {\n    prepared_stats_flush(ex->dc ? ex->dc : dc);",
    dedent("""\
    static void sampler_pending_clear(DrawCtx *cx) {
        nvn_sampler_authored_release(cx->sampler_pending.authored);
        cx->sampler_pending = (SamplerPending){0};
    }

    void vk_exec_draw_prepared_stats_flush(VkExec *ex) {
        DrawCtx *cx = ex->dc ? ex->dc : dc;
        sampler_pending_clear(cx);
        cx->sampler_issue = (SamplerIssued){0};
        prepared_stats_flush(cx);"""))
one(draw, "        for (int i = 0; i < PL.nsets; i++) pool_write_to(PL.sets[i], binding, id, view, samp);",
    "        for (int i = 0; i < PL.nsets; i++) if (PL.sets[i]) pool_write_to(PL.sets[i], binding, id, view, samp);")
one(draw, "// Writes entry e (binding * VK_POOL_TEX + id) of set as PL.view / PL.samp hold it now.",
    "// Writes an image entry to the current publication. Sampler cells never enter this mutable image log.")
one(draw, "// An entry whose wanted value PL.view / PL.samp already hold: into the current set, and into the log for the others",
    "// Writes the current image entry into the current set and the log for the others")
one(draw, "// The current set gets the entries written into other sets in [from, to) of the log, as PL.view / PL.samp hold them now.",
    "// The current set gets the image entries written to the other sets in [from, to) of the log.")
one(draw, "void vk_exec_draw_shutdown(void) {\n    sampler_publication_shutdown();",
    "void vk_exec_draw_shutdown(void) {")
one(draw, "    PL.ready = 0;\n    PL.publication_updates = 0;",
    "    // The renderer is idle, but the public done tick can precede the completion callback. Only dispose\n"
    "    // those sampler publications whose typed recording uses have actually settled.\n"
    "    sampler_publication_shutdown();\n    PL.ready = 0;\n    PL.publication_updates = 0;")
