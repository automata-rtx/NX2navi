// An optional receipt from the ordinary binding and issue paths. The worker receives values only.
#include "vk_binding_shadow_model.h"

enum { VK_BS_QUEUE = 32, VK_BS_WINDOWS = 128, VK_BS_CAPTURES = 12 };
typedef struct {
    uint64_t attempts, issued, producer_ns, emit_ns, pool_ns, observer_ns, worker_ns;
    uint64_t outcome[VK_BS_RESULTS], paid[VK_BS_RESULTS], paths[VK_BS_PATHS];
    uint64_t effect[VK_BS_ISSUE_EFFECTS], equal[VK_BS_KINDS], changed[VK_BS_KINDS];
    uint64_t gate[VK_BS_PRODUCER_GATES], gate_ns[VK_BS_PRODUCER_GATES];
    uint64_t offset[2], same_bytes[2], changed_bytes[2], unknown_bytes[2];
    uint64_t changed_bands[4], changed_ns[4];
    uint64_t phase_ns[VK_BS_TIMES], proof[VK_BS_KINDS];
} VkBindingShadowReceipt;
typedef struct {
    PlatMutex lock;
    PlatCond available;
    PlatThread *worker;
    uint32_t read, write, count;
    int stop, configured;
    uint64_t dropped, dropped_ns;
    VkBindingShadowPacket queue[VK_BS_QUEUE], prior[VK_BS_BANK];
    VkBindingShadowReceipt window[VK_BS_WINDOWS];
} VkBindingShadowState;
static VkBindingShadowState binding_shadow = {.lock = PLAT_MUTEX_INIT, .available = PLAT_COND_INIT};

typedef struct {
    VkExec *ex;
    const EffectDeclaration *effect;
    uint64_t started, emit_started, pool_started, issue_started;
    uint32_t captures;
    struct {
        VkDescriptorBufferInfo desc;
        VkBindingShadowSlot bytes;
        unsigned stage, slot;
    } ub[VK_BS_CAPTURES];
    VkBindingShadowPacket packet;
} VkBindingShadowPending;
static _Thread_local VkBindingShadowPending binding_shadow_pending;

static void binding_shadow_emit(uint64_t window, const VkBindingShadowReceipt *r) {
    if (!r->attempts) return;
    rt_log("binding shadow: window=%llu samples=%llu issued=%llu ns=%llu/%llu/%llu observer=%llu/%llu "
           "paths=%llu/%llu/%llu/%llu drops=%llu/%llu",
           (unsigned long long)window, (unsigned long long)r->attempts, (unsigned long long)r->issued,
           (unsigned long long)r->producer_ns, (unsigned long long)r->emit_ns, (unsigned long long)r->pool_ns,
           (unsigned long long)r->observer_ns, (unsigned long long)r->worker_ns,
           (unsigned long long)r->paths[0], (unsigned long long)r->paths[1],
           (unsigned long long)r->paths[2], (unsigned long long)r->paths[3],
           (unsigned long long)__atomic_load_n(&binding_shadow.dropped, __ATOMIC_RELAXED),
           (unsigned long long)__atomic_load_n(&binding_shadow.dropped_ns, __ATOMIC_RELAXED));
    char line[2048];
    int n = snprintf(line, sizeof line, "binding shadow detail: window=%llu gate_count/ns",
                     (unsigned long long)window);
    for (unsigned i = 0; i < VK_BS_RESULTS; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu/%llu",
                      (unsigned long long)r->outcome[i], (unsigned long long)r->paid[i]);
    n += snprintf(line + n, sizeof line - n, " producer_gate_count/ns");
    for (unsigned i = 0; i < VK_BS_PRODUCER_GATES; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu/%llu",
                      (unsigned long long)r->gate[i], (unsigned long long)r->gate_ns[i]);
    n += snprintf(line + n, sizeof line - n, " effects");
    for (unsigned i = 0; i < VK_BS_ISSUE_EFFECTS; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu", (unsigned long long)r->effect[i]);
    n += snprintf(line + n, sizeof line - n, " slots_equal/changed");
    for (unsigned i = 0; i < VK_BS_KINDS; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu/%llu",
                      (unsigned long long)r->equal[i], (unsigned long long)r->changed[i]);
    n += snprintf(line + n, sizeof line - n, " slots_changed_band_count/ns");
    for (unsigned i = 0; i < 4; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu/%llu",
                      (unsigned long long)r->changed_bands[i], (unsigned long long)r->changed_ns[i]);
    n += snprintf(line + n, sizeof line - n, " offset/same_bytes/changed_bytes/unknown");
    for (unsigned i = 0; i < 2; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu/%llu/%llu/%llu",
                      (unsigned long long)r->offset[i], (unsigned long long)r->same_bytes[i],
                      (unsigned long long)r->changed_bytes[i], (unsigned long long)r->unknown_bytes[i]);
    n += snprintf(line + n, sizeof line - n, " phase_ns");
    for (unsigned i = 0; i < VK_BS_TIMES; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu", (unsigned long long)r->phase_ns[i]);
    n += snprintf(line + n, sizeof line - n, " proven_members");
    for (unsigned i = 0; i < VK_BS_KINDS; ++i)
        n += snprintf(line + n, sizeof line - n, " %llu", (unsigned long long)r->proof[i]);
    rt_log("%s", line);
}

static void binding_shadow_worker(void *arg) {
    VkBindingShadowState *s = arg;
    uint64_t reported = 0;
    for (;;) {
        plat_mutex_lock(&s->lock);
        while (!s->count && !s->stop) plat_cond_wait(&s->available, &s->lock);
        if (!s->count && s->stop) {
            plat_mutex_unlock(&s->lock);
            break;
        }
        const VkBindingShadowPacket p = s->queue[s->read];
        s->read = (s->read + 1) % VK_BS_QUEUE;
        --s->count;
        plat_mutex_unlock(&s->lock);
        const uint64_t t = kern_now_ns();
        const uint32_t ix = (uint32_t)(p.context ^ p.program ^ (p.layout >> 5) ^ p.opcode) % VK_BS_BANK;
        VkBindingShadowPacket *prior = &s->prior[ix];
        const VkBindingShadowDelta d = vk_bs_compare(&p, prior->issued && vk_bs_same_layout(&p, prior) ? prior : NULL);
        if (p.ready && p.issued && p.described)
            *prior = p;
        uint64_t frame_window = p.frame / 60;
        // The game's context is normally ordered. Preserve delayed or very long captures in an explicit overflow bin.
        const uint64_t bin = frame_window < VK_BS_WINDOWS - 1 && frame_window >= reported ?
            frame_window : VK_BS_WINDOWS - 1;
        while (reported + 1 < bin && bin < VK_BS_WINDOWS - 1) {
            binding_shadow_emit(reported, &s->window[reported]);
            memset(&s->window[reported], 0, sizeof s->window[reported]);
            ++reported;
        }
        VkBindingShadowReceipt *r = &s->window[bin];
        ++r->attempts;
        r->issued += p.issued;
        r->producer_ns += p.producer_ns;
        r->emit_ns += p.emit_ns;
        r->pool_ns += p.pool_ns;
        r->observer_ns += p.observer_ns;
        r->worker_ns += kern_now_ns() - t;
        ++r->paths[p.path];
        ++r->outcome[d.result];
        r->paid[d.result] += p.producer_ns;
        for (unsigned i = 0; i < VK_BS_PRODUCER_GATES; ++i) {
            if (!(p.gates & (1u << i))) continue;
            ++r->gate[i];
            r->gate_ns[i] += p.producer_ns;
        }
        for (unsigned i = 0; i < VK_BS_ISSUE_EFFECTS; ++i) r->effect[i] += !!(p.effects & (1u << i));
        uint32_t changed = 0;
        for (unsigned i = 0; i < VK_BS_KINDS; ++i) {
            r->equal[i] += d.equal[i];
            r->changed[i] += d.changed[i];
            r->proof[i] += p.proof[i];
            changed += d.changed[i];
        }
        if (d.result >= VK_BS_SPECIAL) {
            const unsigned band = !changed ? 0 : changed == 1 ? 1 : changed <= 4 ? 2 : 3;
            ++r->changed_bands[band];
            r->changed_ns[band] += p.producer_ns;
        }
        for (unsigned i = 0; i < 2; ++i) {
            r->offset[i] += d.offset[i];
            r->same_bytes[i] += d.same_bytes[i];
            r->changed_bytes[i] += d.changed_bytes[i];
            r->unknown_bytes[i] += d.unknown_bytes[i];
        }
        for (unsigned i = 0; i < VK_BS_TIMES; ++i) r->phase_ns[i] += p.phase_ns[i];
    }
    for (uint64_t i = reported; i < VK_BS_WINDOWS; ++i) binding_shadow_emit(i, &s->window[i]);
}

static int binding_shadow_on(void) {
    int configured = __atomic_load_n(&binding_shadow.configured, __ATOMIC_ACQUIRE);
    if (configured) return configured == 1;
    const char *value = cfg_get("NX2NAVI_BINDING_SHADOW");
    if (!value || strcmp(value, "1")) {
        __atomic_store_n(&binding_shadow.configured, 2, __ATOMIC_RELEASE);
        return 0;
    }
    plat_mutex_lock(&binding_shadow.lock);
    configured = __atomic_load_n(&binding_shadow.configured, __ATOMIC_RELAXED);
    if (!configured) {
        binding_shadow.worker = plat_thread_new_ex(binding_shadow_worker, &binding_shadow, "Binding shadow", 1u << 20);
        configured = binding_shadow.worker ? 1 : 2;
        __atomic_store_n(&binding_shadow.configured, configured, __ATOMIC_RELEASE);
        rt_log("binding shadow: %s", configured == 1 ? "enabled, 8 consecutive bindings per 256" : "worker unavailable");
    }
    plat_mutex_unlock(&binding_shadow.lock);
    return configured == 1;
}

static void binding_shadow_publish(VkBindingShadowPending *hold) {
    VkBindingShadowState *s = &binding_shadow;
    VkBindingShadowPacket *p = &hold->packet;
    const uint64_t t = kern_now_ns();
    hold->ex = NULL;
    if (plat_mutex_trylock(&s->lock)) {
        if (!s->stop && s->count < VK_BS_QUEUE) {
            s->queue[s->write] = *p;
            s->queue[s->write].observer_ns += kern_now_ns() - t;
            s->write = (s->write + 1) % VK_BS_QUEUE;
            ++s->count;
            plat_cond_signal(&s->available);
            plat_mutex_unlock(&s->lock);
            return;
        }
        plat_mutex_unlock(&s->lock);
    }
    __atomic_fetch_add(&s->dropped, 1, __ATOMIC_RELAXED);
    __atomic_fetch_add(&s->dropped_ns, p->producer_ns, __ATOMIC_RELAXED);
}

static void binding_shadow_flush(VkExec *ex) {
    VkBindingShadowPending *hold = &binding_shadow_pending;
    if (hold->ex == ex) binding_shadow_publish(hold);
}

static void binding_shadow_shutdown(void) {
    VkBindingShadowState *s = &binding_shadow;
    if (__atomic_exchange_n(&s->configured, 2, __ATOMIC_ACQ_REL) != 1) return;
    if (binding_shadow_pending.ex) binding_shadow_publish(&binding_shadow_pending);
    plat_mutex_lock(&s->lock);
    s->stop = 1;
    plat_cond_signal(&s->available);
    plat_mutex_unlock(&s->lock);
    plat_thread_join(s->worker);
    s->worker = NULL;
}

static VkBindingShadowPending *binding_shadow_begin(VkExec *ex, const VkPipeInfo *info) {
    VkBindingShadowPending *hold = &binding_shadow_pending;
    static _Thread_local uint32_t draws;
    if (hold->ex) binding_shadow_publish(hold);
    const EffectDeclaration *effect = effect_current;
    if (!effect || info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS) return NULL;
    switch (effect->opcode) {
        case OP_DRAW: case OP_DRAW_IDX: case OP_DRAW_IDX_IND: case OP_DRAW_MESH: case OP_DRAW_MESH_IND: break;
        default: return NULL;
    }
    // Consecutive samples expose reuse within a submission without sampling only successful or adjacent equal draws.
    const uint32_t draw = draws++;
    const unsigned start = ((draw >> 8) * UINT32_C(2654435761)) >> 27;
    if (((draw >> 3) & 31) != start) return NULL;
    const uint64_t t = kern_now_ns();
    memset(hold, 0, sizeof *hold);
    hold->ex = ex;
    hold->effect = effect;
    VkBindingShadowPacket *p = &hold->packet;
    p->context = (uintptr_t)ex->dc;
    p->program = effect->program_serial;
    p->opcode = (uint16_t)effect->opcode;
    p->layout = (uintptr_t)info->layout;
    p->pool = info->pool != 0;
    p->frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    const RcRegistryPosition at = vk_exec_resource_position();
    p->scene = at.scene;
    p->ordinal = at.ordinal;
    hold->started = t;
    p->observer_ns = kern_now_ns() - t;
    return hold;
}

static BindingShadowTimer binding_shadow_time(const VkExec *ex, unsigned kind) {
    const VkBindingShadowPending *hold = &binding_shadow_pending;
    if (hold->ex != ex || hold->packet.ready) return (BindingShadowTimer){0};
    return (BindingShadowTimer){.kind = kind, .started = kern_now_ns(), .origin = hold->started,
        .auth = hold->packet.phase_ns[VK_BS_AUTH_WORK], .observer = hold->packet.observer_ns,
        .fallback = hold->packet.phase_ns[VK_BS_FALLBACK_WORK]};
}

static void binding_shadow_time_end(BindingShadowTimer *t) {
    if (!t->started || t->origin != binding_shadow_pending.started) return;
    VkBindingShadowPacket *p = &binding_shadow_pending.packet;
    const uint64_t ns = kern_now_ns() - t->started;
    uint64_t child = p->observer_ns - t->observer;
    if (t->kind != VK_BS_AUTH_WORK) child += p->phase_ns[VK_BS_AUTH_WORK] - t->auth;
    if (t->kind == VK_BS_READ_IMAGE_WORK) child += p->phase_ns[VK_BS_FALLBACK_WORK] - t->fallback;
    p->phase_ns[t->kind] += ns - (child < ns ? child : ns);
}

static void binding_shadow_proven(const VkExec *ex, unsigned kind, uint32_t members) {
    VkBindingShadowPending *hold = &binding_shadow_pending;
    if (hold->ex == ex && !hold->packet.ready) hold->packet.proof[kind] += members;
}

static void binding_shadow_ubo(const VkExec *ex, unsigned st, unsigned slot, VkDescriptorBufferInfo bi,
                               const uint8_t *bytes) {
    VkBindingShadowPending *hold = &binding_shadow_pending;
    if (hold->ex != ex || hold->effect != effect_current || hold->packet.ready ||
        hold->captures == VK_BS_CAPTURES || !bytes || !bi.range || bi.range > VK_BS_WORD_LIMIT) return;
    const uint64_t started = kern_now_ns();
    unsigned n = hold->captures;
    if (vk_bs_add_bytes(&hold->packet, &hold->ub[n].bytes, bytes, bi.range)) {
        hold->ub[n].stage = st;
        hold->ub[n].slot = slot;
        hold->ub[n].desc = bi;
        ++hold->captures;
    }
    hold->packet.observer_ns += kern_now_ns() - started;
}

static void binding_shadow_finish(VkBindingShadowPending *hold, const VkPipeInfo *info, const VkDescSlot *d,
                                  uint32_t nd, unsigned path, unsigned special, VkDescriptorSet pool) {
    VkBindingShadowPacket *p = &hold->packet;
    const uint64_t t = kern_now_ns();
    p->producer_ns = (hold->emit_started ? hold->emit_started : t) - hold->started;
    p->producer_ns -= p->observer_ns < p->producer_ns ? p->observer_ns : p->producer_ns;
    p->emit_ns = hold->emit_started ? (hold->pool_started ? hold->pool_started : t) - hold->emit_started : 0;
    p->pool_ns = hold->pool_started ? t - hold->pool_started : 0;
    p->path = (uint8_t)path;
    p->special = special != 0;
    p->ready = 1;
    p->pool_set = (uintptr_t)pool;
    p->described = d && nd <= VK_BS_SLOTS;
    p->count = nd;
    if (p->described) {
        uint32_t j = 0;
        for (uint32_t i = 0; i < info->n_bindings; ++i) {
            const VkPipeBinding *b = &info->bindings[i];
            const uint32_t count = b->count ? b->count : 1;
            if (count > nd - j) { p->described = 0; break; }
            unsigned kind = VK_BS_IMAGE;
            if (b->kind == VK_PIPE_SUPPORT) kind = VK_BS_SUPPORT;
            else if (b->kind == GFX_RES_UBO) kind = VK_BS_UBO;
            else if (b->kind == GFX_RES_SSBO) kind = VK_BS_SSBO;
            else if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER ||
                     b->type == VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER) kind = VK_BS_TEXEL;
            for (uint32_t k = 0; k < count; ++k, ++j) {
                VkBindingShadowSlot *m = &p->slots[j];
                m->slot = (uint32_t)b->set << 24 | (uint32_t)b->stage << 16 | b->binding;
                m->type = (uint32_t)b->type;
                m->kind = (uint8_t)kind;
                if (path == VK_BS_STABLE) ++p->proof[kind];
                if (kind <= VK_BS_SSBO || kind == VK_BS_SUPPORT) {
                    VkDescriptorBufferInfo bi = d[j].buffer;
                    m->descriptor[0] = (uintptr_t)bi.buffer;
                    m->descriptor[1] = bi.offset;
                    m->descriptor[2] = bi.range;
                    if (kind != VK_BS_UBO) continue;
                    for (unsigned u = 0; u < hold->captures; ++u) {
                        const VkDescriptorBufferInfo a = hold->ub[u].desc;
                        if (hold->ub[u].stage != (unsigned)nvn_stage_of(b->stage) ||
                            hold->ub[u].slot != (unsigned)b->res->slot + k ||
                            a.buffer != bi.buffer || a.offset != bi.offset || a.range != bi.range) continue;
                        m->byte_start = hold->ub[u].bytes.byte_start;
                        m->byte_count = hold->ub[u].bytes.byte_count;
                        m->captured = 1;
                        break;
                    }
                } else if (kind == VK_BS_TEXEL) m->descriptor[0] = (uintptr_t)d[j].view;
                else {
                    m->descriptor[0] = (uintptr_t)d[j].image.imageView;
                    m->descriptor[1] = (uintptr_t)d[j].image.sampler;
                    m->descriptor[2] = d[j].image.imageLayout;
                    if (hold->ex->dc->bind_images[j]) p->effects |= VK_BS_IMAGE_USE;
                    if (b->kind == GFX_RES_IMG && b->res && (b->res->flags & 1)) p->effects |= VK_BS_WRITE;
                }
            }
        }
        if (j != nd) p->described = 0;
    }
    if (!p->described) p->gates |= VK_BS_NO_PACKED;
    p->observer_ns += kern_now_ns() - t;
}

static void binding_shadow_abort(VkBindingShadowPending **tracked) {
    VkBindingShadowPending *hold = *tracked;
    if (!hold || hold->packet.ready) return;
    const uint64_t t = kern_now_ns();
    VkBindingShadowPacket *p = &hold->packet;
    p->producer_ns = (hold->emit_started ? hold->emit_started : t) - hold->started;
    p->producer_ns -= p->observer_ns < p->producer_ns ? p->observer_ns : p->producer_ns;
    p->emit_ns = hold->emit_started ? (hold->pool_started ? hold->pool_started : t) - hold->emit_started : 0;
    p->pool_ns = hold->pool_started ? t - hold->pool_started : 0;
    binding_shadow_publish(hold);
}

static void binding_shadow_issue_begin(const VkExec *ex) {
    VkBindingShadowPending *hold = &binding_shadow_pending;
    VkBindingShadowPacket *p = &hold->packet;
    if (hold->ex != ex || hold->effect != effect_current || !p->ready) return;
    const RcRegistryPosition at = vk_exec_resource_position();
    if (p->scene != at.scene || p->ordinal != at.ordinal) return;
    const uint64_t t = kern_now_ns();
    const DrawCtx *cx = ex->dc;
    p->issued = 1;
    p->command = (uintptr_t)ex->cb;
    p->owner = (uintptr_t)cx->res;
    p->fence = ex->fence;
    p->incarnation = cx->prep_incarnation;
    p->capture = vk_usnap_capture();
    p->effects |= ((effect_current->companion_writes || cx->compute_write_count || cx->plane_storage_count) ? VK_BS_WRITE : 0) |
        (cx->regular_count ? VK_BS_REGULAR : 0) | (cx->cpu_sample_count ? VK_BS_CPU_IMAGE : 0) |
        (cx->inline_uniform_count ? VK_BS_INLINE : 0) |
        ((cx->table_issue.exec || cx->sampler_issue.exec) ? VK_BS_PUBLICATION : 0) |
        (cx->n_custody ? VK_BS_CUSTODY : 0) | (cx->direct_native_count ? VK_BS_IMAGE_USE : 0);
    hold->issue_started = kern_now_ns();
    p->observer_ns += hold->issue_started - t;
}

static void binding_shadow_issue_end(const VkExec *ex) {
    VkBindingShadowPending *hold = &binding_shadow_pending;
    if (hold->ex != ex || !hold->packet.issued || !hold->issue_started) return;
    hold->packet.phase_ns[VK_BS_ISSUE_WORK] = kern_now_ns() - hold->issue_started;
    binding_shadow_publish(hold);
}
