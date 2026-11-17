// Replay visible player and equipment geometry with two poses. Immutable submit uniforms can be
// bound directly for both frames. Draw-local data and the compact fallback are owned by the packet.
#include "motion_owner.h"

enum { EQUIPMENT_GROUP, PLAYER_GROUP, RIGID_GROUP, NPC_GROUP, MOTION_GROUPS };
static unsigned motion_group(unsigned kind) {
    if (kind == MOTION_HUMANOID) return NPC_GROUP;
    return kind == MOTION_PLAYER ? PLAYER_GROUP : kind == MOTION_WINDMILL ? RIGID_GROUP : EQUIPMENT_GROUP;
}

enum { PLAYER_DRAWS = 80, EQUIPMENT_DRAWS = 96, RIGID_DRAWS = 64, NPC_DRAWS = 160,
       SHIELD_DRAWS = PLAYER_DRAWS + EQUIPMENT_DRAWS + RIGID_DRAWS + NPC_DRAWS, SHIELD_BYTES = 2 * 1024 * 1024 };
typedef struct {
    uint32_t offset, bytes;
} ShieldSlice;
typedef struct {
    unsigned refs;
    uint8_t bytes[];
} MotionMesh;

typedef struct {
    VkBuffer buffer;
    VmaAllocation allocation;
    unsigned refs;
} SailBuffer;
enum { SAIL_BUFFER_BYTES = 256 * 1024, SAIL_BUFFERS = 24 };
static SailBuffer sail_buffers[SAIL_BUFFERS];
static PlatMutex sail_lock = PLAT_MUTEX_INIT;

static void release_sail_buffer(void *ctx) {
    SailBuffer *b = ctx;
    if (b) __atomic_sub_fetch(&b->refs, 1, __ATOMIC_RELEASE);
}

static SailBuffer *acquire_sail_buffer(uint64_t bytes) {
    if (!bytes || bytes > SAIL_BUFFER_BYTES) return NULL;
    SailBuffer *result = NULL;
    plat_mutex_lock(&sail_lock);
    for (unsigned i = 0; i < SAIL_BUFFERS; ++i) {
        SailBuffer *b = sail_buffers + i;
        if (__atomic_load_n(&b->refs, __ATOMIC_ACQUIRE)) continue;
        if (!b->buffer) {
            VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = SAIL_BUFFER_BYTES,
                                     .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
            VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE};
            if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &b->buffer, &b->allocation, NULL) != VK_SUCCESS) break;
        }
        __atomic_store_n(&b->refs, 1, __ATOMIC_RELEASE);
        result = b;
        break;
    }
    plat_mutex_unlock(&sail_lock);
    return result;
}

static void retain_sail_submission(SailBuffer *b, uint64_t fence) {
    __atomic_add_fetch(&b->refs, 1, __ATOMIC_RELAXED);
    vk_completion_add(fence, release_sail_buffer, b);
}

static void release_motion_mesh(MotionMesh *mesh) {
    if (mesh && !__atomic_sub_fetch(&mesh->refs, 1, __ATOMIC_ACQ_REL)) free(mesh);
}

typedef struct ShieldDraw {
    MotionMesh *mesh;
    MotionOwner owner;
    VkPipeState state;
    VkViewport viewport;
    VkRect2D scissor;
    VkImage depth;
    uint64_t camera, order, fence;
    p_draw_idx draw;
    float bias[3], support[3];
    ShieldSlice indices, vertex[16], bank[17];
    const uint8_t *shared_bank[17];
    VkDescriptorBufferInfo submitted[17];
    VkUsnapArena *pose_arena;
    uint32_t size, geom_size, geometry_id, vertex_mask;
    int direct, issued;
    SailBuffer *sail_positions;
    unsigned sail, vertex_count;
    uint64_t first_vertex;
    uint32_t capacity;
    unsigned char *data;
} ShieldDraw;

typedef struct {
    uint64_t frame;
    unsigned count;
    unsigned groups[MOTION_GROUPS], overflow, arena_count;
    uint64_t arena_bytes;
    VkUsnapArena *arenas[4];
    unsigned compact_count;
    struct {
        uint64_t capture, address;
        uint32_t size, capacity;
        uint8_t *data;
    } compact[64];
    ShieldDraw *draws[SHIELD_DRAWS];
    // One-based chains preserve all candidates for the same shape, including conflicting poses.
    uint16_t heads[256], next[SHIELD_DRAWS];
} ShieldFrame;

static ShieldFrame shield_frames[2];
static uint64_t shield_last_frame;
static int shield_had_scene;
static VkImage shield_last_depth;
static uint64_t shield_last_camera;
static uint32_t shield_width, shield_height;
static PlatMutex shield_lock = PLAT_MUTEX_INIT;
static PlatMutex mesh_cache_lock = PLAT_MUTEX_INIT;

static unsigned shape_bucket(const MotionOwner *owner) {
    uint64_t h = owner->lifetime * UINT64_C(0x9e3779b97f4a7c15) + owner->part;
    return (unsigned)((h * UINT64_C(0xd6e8feb86659fd93)) >> 56);
}

static void release_motion_arenas(ShieldFrame *f) {
    for (unsigned i = 0; i < f->arena_count; ++i) vk_usnap_release(f->arenas[i]);
    f->arena_count = 0;
    f->arena_bytes = 0;
}

// Present runs after submission recording drains its workers. Rotate even in menus or if
// motion is turned off, so history can't keep a submission arena alive indefinitely.
void vk_shield_frame(uint64_t frame) {
    ShieldFrame *f = &shield_frames[frame & 1];
    release_motion_arenas(f);
    if (f->groups[RIGID_GROUP]) {
        for (unsigned i = 0; i < f->count; ++i) {
            ShieldDraw *p = f->draws[i];
            if (!p->sail_positions) continue;
            // A hidden sail no longer needs this CPU history slot. Separate references
            // protect the buffer until both GPU submissions that used it complete.
            release_sail_buffer(p->sail_positions);
            p->sail_positions = NULL;
        }
    }
    f->frame = frame;
    if (f->count) memset(f->heads, 0, sizeof f->heads);
    memset(f->groups, 0, sizeof f->groups);
    f->count = f->overflow = f->compact_count = 0;
}

// All dynamic uniforms of a draw come from a single immutable submission. Keep at most
// 16 MiB of arena capacity per history frame. Larger submissions use compact owned bytes.
static int pin_motion_arena(ShieldFrame *f, const VkUsnapView *view) {
    plat_mutex_lock(&shield_lock);
    for (unsigned i = 0; i < f->arena_count; ++i) {
        if (f->arenas[i] == view->arena) {
            plat_mutex_unlock(&shield_lock);
            return 1;
        }
    }
    int fits = f->arena_count < sizeof f->arenas / sizeof *f->arenas &&
               view->arena_size <= (16u << 20) - f->arena_bytes;
    if (fits) {
        vk_usnap_retain(view->arena);
        f->arenas[f->arena_count++] = view->arena;
        f->arena_bytes += view->arena_size;
    }
    plat_mutex_unlock(&shield_lock);
    return fits;
}

// When a whole submission is too large to pin, its shapes can still share a compact camera
// or bone block. The transient address is an identity only within this capture.
static const uint8_t *compact_motion_bank(ShieldFrame *f, uint64_t address, uint32_t size, const uint8_t *src) {
    if (size < 512 || size > 65536) return NULL;
    uint64_t capture = vk_usnap_capture();
    const uint8_t *result = NULL;
    plat_mutex_lock(&shield_lock);
    unsigned i = f->compact_count;
    while (i) {
        --i;
        if (f->compact[i].capture == capture && f->compact[i].address == address && f->compact[i].size == size) {
            result = f->compact[i].data;
            break;
        }
    }
    if (!result && f->compact_count < sizeof f->compact / sizeof *f->compact) {
        i = f->compact_count;
        if (f->compact[i].capacity < size) {
            uint8_t *data = realloc(f->compact[i].data, size);
            if (data) {
                f->compact[i].data = data;
                f->compact[i].capacity = size;
            }
        }
        if (f->compact[i].capacity >= size) {
            memcpy(f->compact[i].data, src, size);
            f->compact[i].capture = capture;
            f->compact[i].address = address;
            f->compact[i].size = size;
            result = f->compact[i].data;
            ++f->compact_count;
        }
    }
    plat_mutex_unlock(&shield_lock);
    return result;
}
static int shield_trace(void) {
    static int trace = -1;
    if (trace < 0) trace = rt_knob("SHIELD_TRACE", "0");
    return trace;
}

typedef struct {
    uint64_t compared, captured, cache_full, reused, misses, geometry_ns, uniform_ns;
} MotionWork;
static MotionWork total_motion_work;
static __thread MotionWork motion_work;

static int shape_owner(VkExec *ex, const GfxShader *vs, MotionOwner *owner) {
    const GfxShaderRes *rs;
    int count = gfx_shader_resources(vs, GFX_RES_UBO, &rs);
    for (int i = 0; i < count; ++i) {
        int bank = rs[i].slot;
        if (bank < 3 || bank > 16) continue;
        const p_bind_buf *u = &ex->ubo[0][bank - 3];
        MotionOwner part;
        if (!vk_usnap_motion_owner(u->addr, u->size, &part)) continue;
        if (owner->model && (owner->model != part.model || owner->part != part.part)) return 0;
        *owner = part;
    }
    return owner->part != 0;
}

static int shield_copy(ShieldDraw *p, ShieldSlice *dst, const void *src, uint64_t addr, uint64_t size) {
    uint32_t aligned = (p->size + 15u) & ~15u;
    if (aligned > SHIELD_BYTES) return 0;
    if (!size || size > SHIELD_BYTES - aligned) return 0;
    // Reuse the allocation on the next frame of this ring slot. A larger mesh only
    // grows its own packet; the common one-shape equipment keeps its small allocation.
    if (aligned + size > p->capacity) {
        uint32_t capacity = p->capacity ? p->capacity : 4096;
        while (capacity < aligned + size) capacity *= 2;
        unsigned char *data = realloc(p->data, capacity);
        if (!data) return 0;
        p->capacity = capacity;
        p->data = data;
    }
    memset(p->data + p->size, 0, aligned - p->size);
    p->size = aligned;
    uint8_t *to = p->data + p->size;
    if (src)
        memcpy(to, src, size);
    else if (!addr || !vk_usnap_read(addr, size, to))
        return 0;
    *dst = (ShieldSlice){p->size, (uint32_t)size};
    p->size += (uint32_t)size;
    return 1;
}

// Static, weighted vertices are shared by all poses. The history comparison proves the
// current packet still has the previous geometry. Keep that geometry on the GPU and
// upload only the new pose. Never overwrite bytes referenced by an in-flight frame.
enum { PLAYER_MESH_BYTES = 12u << 20, PLAYER_MESH_ENTRIES = 64 };
static struct {
    VkBuffer buffer;
    VmaAllocation allocation;
    uint8_t *mapped;
    struct { uint32_t offset, size; uint8_t *bytes; int uploaded; } entries[PLAYER_MESH_ENTRIES];
    unsigned count, used, cpu_used;
    int attempted;
} player_mesh;

static const uint8_t *geometry_bytes(const ShieldDraw *p) {
    return p->geometry_id ? player_mesh.entries[p->geometry_id - 1].bytes : p->mesh ? p->mesh->bytes : p->data;
}

// A mesh seen by another depth pass can still recur every frame. Keep its CPU
// data independently of the choice of scene depth. Only selected meshes need GPU space.
static unsigned remember_geometry(const ShieldDraw *p) {
    for (unsigned i = 0; i < player_mesh.count; ++i)
        if (player_mesh.entries[i].size == p->geom_size &&
            !memcmp(player_mesh.entries[i].bytes, p->data, p->geom_size)) return i + 1;
    if (player_mesh.count == PLAYER_MESH_ENTRIES || p->geom_size > PLAYER_MESH_BYTES - player_mesh.cpu_used) return 0;
    uint8_t *bytes = malloc(p->geom_size);
    if (!bytes) return 0;
    memcpy(bytes, p->data, p->geom_size);
    unsigned i = player_mesh.count++;
    player_mesh.entries[i].bytes = bytes;
    player_mesh.entries[i].size = p->geom_size;
    player_mesh.cpu_used += p->geom_size;
    return i + 1;
}

// Test the actual bound ranges against the retained index and vertex bytes. A changed
// stream, layout or topology takes the full capture path and has to earn fresh history.
static int reuse_motion_geometry(VkExec *ex, ShieldDraw *p, const ShieldFrame *last) {
    for (unsigned entry = last->heads[shape_bucket(&p->owner)]; entry; entry = last->next[entry - 1]) {
        const ShieldDraw *q = last->draws[entry - 1];
        if (q->owner.lifetime != p->owner.lifetime || q->owner.part != p->owner.part ||
            q->draw.ibuf != p->draw.ibuf || q->draw.count != p->draw.count || q->draw.itype != p->draw.itype ||
            q->draw.base_vertex != p->draw.base_vertex || q->vertex_mask != p->vertex_mask ||
            memcmp(q->state.vattr, p->state.vattr, sizeof p->state.vattr) ||
            memcmp(q->state.vstream, p->state.vstream, sizeof p->state.vstream)) continue;
        const uint8_t *data = geometry_bytes(q);
        if (shield_trace()) motion_work.compared += q->indices.bytes;
        if (!vk_usnap_equal_tail(p->draw.ibuf, q->indices.bytes, 0, data + q->indices.offset)) continue;
        unsigned j = 0;
        for (; j < 16; ++j) {
            ShieldSlice v = q->vertex[j];
            if (!v.bytes) continue;
            // The indices already matched. Per-vertex attributes have unsigned offsets,
            // so this draw cannot fetch any byte before its smallest effective vertex.
            uint64_t skip = q->first_vertex * p->state.vstream[j].stride;
            if (shield_trace() && skip < v.bytes) motion_work.compared += v.bytes - skip;
            if (v.bytes > ex->vbuf[j].size || skip >= v.bytes ||
                !vk_usnap_equal_tail(ex->vbuf[j].address, v.bytes, skip, data + v.offset)) break;
        }
        if (j != 16) continue;
        // A cache entry must earn its place by recurring with the same fetched data.
        // Rigid equipment shares the same proof and lifetime checks as the animated mesh.
        unsigned id = q->geometry_id;
        if (q->mesh) {
            __atomic_add_fetch(&q->mesh->refs, 1, __ATOMIC_RELAXED);
            p->mesh = q->mesh;
        } else if (!id) {
            plat_mutex_lock(&mesh_cache_lock);
            id = remember_geometry(q);
            plat_mutex_unlock(&mesh_cache_lock);
        }
        if (!id && !p->mesh) {
            // A full permanent GPU mesh table only affects reference redraw uploads.
            // Retain an exact match across the two frames without recapturing its geometry.
            if (shield_trace()) ++motion_work.cache_full;
            p->mesh = malloc(sizeof *p->mesh + q->geom_size);
            if (!p->mesh) return 0;
            p->mesh->refs = 1;
            memcpy(p->mesh->bytes, data, q->geom_size);
        }
        p->vertex_count = q->vertex_count;
        p->first_vertex = q->first_vertex;
        p->indices = q->indices;
        memcpy(p->vertex, q->vertex, sizeof p->vertex);
        p->geom_size = q->geom_size;
        p->geometry_id = id;
        return 1;
    }
    return 0;
}

static int shield_geometry(VkExec *ex, ShieldDraw *p) {
    const p_draw_idx *d = &p->draw;
    unsigned width = d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2 : 4;
    if (d->base_vertex < 0 || !shield_copy(p, &p->indices, NULL, d->ibuf, (uint64_t)d->count * width)) return 0;
    uint32_t low = UINT32_MAX, high = 0;
    if (width == 2) {
        const uint16_t *indices = (const uint16_t *)p->data;
        for (int i = 0; i < d->count; ++i) {
            if (indices[i] > high) high = indices[i];
            if (indices[i] < low) low = indices[i];
        }
    } else {
        const uint32_t *indices = (const uint32_t *)p->data;
        for (int i = 0; i < d->count; ++i) {
            if (indices[i] > high) high = indices[i];
            if (indices[i] < low) low = indices[i];
        }
    }
    if ((uint64_t)d->base_vertex + high >= UINT32_MAX) return 0;
    p->vertex_count = (uint32_t)d->base_vertex + high + 1;
    p->first_vertex = (uint64_t)d->base_vertex + low;
    for (unsigned i = 0; i < 16; ++i) {
        if (!(p->vertex_mask & (1u << i))) continue;
        va_st a;
        memcpy(&a, &p->state.vattr[i], sizeof a);
        if (!a.fmt) continue;
        if (a.stream >= 16) return 0;
        if (p->vertex[a.stream].bytes) continue;
        const NVNbufferRange *v = &ex->vbuf[a.stream];
        const vs_st *stream = &p->state.vstream[a.stream];
        uint64_t bytes = ((uint64_t)high + d->base_vertex + 1) * stream->stride;
        if (stream->divisor || !bytes || bytes > v->size ||
            !shield_copy(p, &p->vertex[a.stream], NULL, v->address, bytes))
            return 0;
    }
    p->geom_size = p->size;
    return 1;
}

static const uint8_t *pose_bank(const ShieldDraw *p, unsigned slot) {
    return p->shared_bank[slot] ? p->shared_bank[slot] : p->data + p->bank[slot].offset;
}

static int same_pose(const ShieldDraw *a, const ShieldDraw *b) {
    for (unsigned i = 0; i < 17; ++i) {
        uint32_t bytes = a->bank[i].bytes;
        if (bytes != b->bank[i].bytes) return 0;
        if (bytes && pose_bank(a, i) != pose_bank(b, i) && memcmp(pose_bank(a, i), pose_bank(b, i), bytes)) return 0;
    }
    return 1;
}

static int shield_uniforms(VkExec *ex, ShieldFrame *f, ShieldDraw *p) {
    int pinned = -1;
    const GfxShaderRes *r;
    int n = gfx_shader_resources(p->state.vs, GFX_RES_UBO, &r);
    for (int i = 0; i < n; ++i) {
        int slot = r[i].slot;
        if (slot < 0 || slot > 16 || r[i].count > 1) return 0;
        if (p->bank[slot].bytes) continue;
        if (slot == 0) {
            uint8_t bank[VK_C0_BYTES] = {0};
            if (c0_on()) vk_c0_fill(bank, 0, ex->ssbo[0], ex->ubo[0], ex->dc->c0_dim, ex->dc->c0_binst);
            if (!shield_copy(p, &p->bank[0], bank, 0, sizeof bank)) return 0;
        } else if (slot == 1) {
            const uint8_t *ctl, *code;
            uint32_t len;
            if (!find_stage(ex->dc, ex->prog, NVN_STAGE_VS, &ctl, &code, &len)) return 0;
            uint32_t off = ctl_c1(ctl, len);
            if (ctl_nvn2(ctl)) memcpy(&len, ctl + 0x44, 4);
            if (off >= len || !shield_copy(p, &p->bank[1], code + off, 0, len - off)) return 0;
        } else {
            if (slot < 3) return 0;
            const p_bind_buf *u = &ex->ubo[0][slot - 3];
            VkUsnapView view;
            if (!u->size || u->size > SHIELD_BYTES || !vk_usnap_view(u->addr, u->size, &view)) return 0;
            if (pinned < 0) pinned = pin_motion_arena(f, &view);
            if (pinned) {
                p->pose_arena = view.arena;
                p->shared_bank[slot] = view.bytes;
                p->bank[slot].bytes = (uint32_t)u->size;
                if (view.uniform.offset % LIM.ubo_align == 0 && u->size <= LIM.ubo_max)
                    p->submitted[slot] = view.uniform;
            } else {
                p->shared_bank[slot] = compact_motion_bank(f, u->addr, (uint32_t)u->size, view.bytes);
                if (p->shared_bank[slot]) p->bank[slot].bytes = (uint32_t)u->size;
                else if (!shield_copy(p, &p->bank[slot], view.bytes, 0, u->size)) return 0;
            }
        }
    }
    return 1;
}

static ShieldDraw *shield_capture(VkExec *ex, const p_draw_idx *d, const VkPipeState *s) {
    if (!motion_owner_enabled() || !vk_dlaa_available() || !s->vs ||
        ex->ubo[0][0].size != 0x3500 || !ex->color[0].image || !s->ds.dt ||
        (!s->ds.dw && s->ds.df != NVN_DEPTH_FUNC_EQUAL) || s->color.blend_en || s->ds.st || s->ms.a2c ||
        !ex->depth.image || ex->depth.format != VK_FORMAT_D32_SFLOAT || ex->depth.level || ex->depth.base_layer ||
        ex->pass_layers != 1 || ex->depth.layers != 1 || s->samples > 1 || s->raster_discard || d->instances > 1 ||
        d->base_instance || d->itype == NVN_INDEX_TYPE_UNSIGNED_BYTE)
        return NULL;
    MotionOwner owner = {0};
    if (!shape_owner(ex, s->vs, &owner)) return NULL;
    int sail = owner.kind == MOTION_WINDMILL && owner.part == 7 && ex->motion_attachment && s->ds.dw &&
               vk_sail_depth_shader(s->vs);
    static int sail_only = -1;
    if (sail_only < 0) sail_only = rt_knob("DRAW_VELOCITY_SAIL_ONLY", "0");
    if (sail_only && !sail) return NULL;
    const GfxShaderRes *resources;
    if ((!sail && gfx_shader_resources(s->vs, GFX_RES_TEX, &resources)) || gfx_shader_resources(s->vs, GFX_RES_IMG, &resources) ||
        gfx_shader_resources(s->vs, GFX_RES_SSBO, &resources))
        return NULL;
    VkViewport v = draw_viewport(ex);
    if (v.width != ex->depth.width || -v.height != ex->depth.height || fabsf(v.x) > 1 || fabsf(v.y + v.height) > 1)
        return NULL;
    int pending = 0, has = 0;
    const GfxShader *variant;
    if (sail) variant = vk_sail_history_shader(s->vs);
    else {
        ex->dc->sf_mvprev = 1;
        variant = shader_for(ex, NVN_STAGE_VS, &has, &pending, 0);
        ex->dc->sf_mvprev = 0;
    }
    if (!variant || pending) return NULL;
    GfxShaderIo io[32];
    uint32_t extra = gfx_shader_outputs(variant, io) & ~gfx_shader_outputs(s->vs, io);
    unsigned banks = gfx_shader_mvprev_banks(variant);
    if (!extra || (!sail && (!(banks & (1u << 3)) || !(banks & ~(1u << 3))))) return NULL;
    if (!__atomic_load_n(&LIM.ubo_max, __ATOMIC_ACQUIRE)) limits_init();

    uint64_t frame = vk_dlaa_scene_frame();
    ShieldFrame *f = &shield_frames[frame & 1];
    const GfxShader *fs = mo_fs(31 - __builtin_clz(extra));
    if (!fs) return NULL;
    ShieldDraw *p = ex->dc->motion_packet;
    if (!p) {
        p = calloc(1, sizeof *p);
        if (!p) return NULL;
        ex->dc->motion_packet = p;
    }
    release_motion_mesh(p->mesh);
    release_sail_buffer(p->sail_positions);
    memset(p, 0, offsetof(ShieldDraw, capacity));
    p->sail = sail;
    p->owner = owner;
    p->draw = *d;
    p->state = *s;
    p->depth = ex->depth.image;
    p->camera = ex->ubo[0][0].addr;
    p->order = vk_exec_stream_pos();
    p->fence = ex->fence;
    p->viewport = v;
    p->scissor = vk_exec_scissor(ex);
    support_in(ex, p->support);
    p->bias[0] = ex->poly_offset.units;
    p->bias[1] = ex->poly_offset.clamp;
    p->bias[2] = ex->poly_offset.factor;
    p->vertex_mask = gfx_shader_inputs(p->state.vs, NULL);
    const ShieldFrame *last = &shield_frames[(frame & 1) ^ 1];
    int trace = shield_trace();
    uint64_t start = trace ? plat_now_ns() : 0;
    int reused = last->frame + 1 == frame && reuse_motion_geometry(ex, p, last);
    int geometry = reused || shield_geometry(ex, p);
    uint64_t pose_start = trace ? plat_now_ns() : 0;
    int captured = geometry && (sail || shield_uniforms(ex, f, p));
    if (trace) {
        motion_work.reused += reused;
        motion_work.misses += !reused;
        motion_work.captured += reused ? 0 : p->geom_size;
        motion_work.geometry_ns += pose_start - start;
        motion_work.uniform_ns += plat_now_ns() - pose_start;
    }
    if (!captured) return NULL;
    p->state.fs = fs;
    p->state.vs = variant;
    const unsigned group = motion_group(owner.kind);
    static const unsigned limits[MOTION_GROUPS] = {EQUIPMENT_DRAWS, PLAYER_DRAWS, RIGID_DRAWS, NPC_DRAWS};
    ShieldDraw *published = NULL;
    plat_mutex_lock(&shield_lock);
    if (trace) {
#define MOTION_ACC(field) total_motion_work.field += motion_work.field
        MOTION_ACC(compared);
        MOTION_ACC(captured);
        MOTION_ACC(cache_full);
        MOTION_ACC(reused);
        MOTION_ACC(misses);
        MOTION_ACC(geometry_ns);
        MOTION_ACC(uniform_ns);
#undef MOTION_ACC
        memset(&motion_work, 0, sizeof motion_work);
    }
    if (f->groups[group] >= limits[group]) {
        f->overflow |= 1u << group;
    } else {
        unsigned i = f->count++;
        unsigned bucket = shape_bucket(&owner);
        ex->dc->motion_packet = f->draws[i];
        f->draws[i] = published = p;
        f->next[i] = f->heads[bucket];
        f->heads[bucket] = (uint16_t)(i + 1);
        ++f->groups[group];
    }
    plat_mutex_unlock(&shield_lock);
    return published;
}

static const ShieldDraw *shield_previous(const ShieldFrame *f, const ShieldDraw *p) {
    const ShieldDraw *found = NULL;
    for (unsigned entry = f->heads[shape_bucket(&p->owner)]; entry; entry = f->next[entry - 1]) {
        const ShieldDraw *q = f->draws[entry - 1];
        if (!q->issued || q->camera != shield_last_camera || q->depth != shield_last_depth ||
            q->owner.lifetime != p->owner.lifetime || q->owner.part != p->owner.part ||
            q->owner.model != p->owner.model || q->state.vs != p->state.vs || q->draw.ibuf != p->draw.ibuf ||
            q->draw.count != p->draw.count || q->draw.base_vertex != p->draw.base_vertex ||
            q->draw.itype != p->draw.itype || q->geom_size != p->geom_size ||
            memcmp(q->state.vattr, p->state.vattr, sizeof p->state.vattr) ||
            memcmp(q->state.vstream, p->state.vstream, sizeof p->state.vstream) ||
            memcmp(q->vertex, p->vertex, sizeof p->vertex) || (!(p->geometry_id && p->geometry_id == q->geometry_id) && !(p->mesh && p->mesh == q->mesh) &&
             memcmp(geometry_bytes(q), geometry_bytes(p), p->geom_size)))
            continue;
        if (found && (p->sail || !same_pose(q, found))) return NULL;
        found = q;
    }
    return found;
}

int vk_shield_original_ready(uint64_t camera, VkImage depth) {
    uint64_t frame = vk_dlaa_scene_frame();
    const ShieldFrame *now = &shield_frames[frame & 1], *last = &shield_frames[(frame & 1) ^ 1];
    if (now->frame != frame || last->frame + 1 != frame || now->overflow || last->overflow) return 0;
    // A shape appearing for the first time correctly leaves camera motion. If a matched
    // shape could only be replayed, resolve the whole scene in its original stream order.
    for (unsigned i = 0; i < now->count; ++i) {
        const ShieldDraw *p = now->draws[i];
        if (!p->sail && p->issued && !p->direct && p->camera == camera && p->depth == depth && shield_previous(last, p)) return 0;
    }
    return 1;
}

static VkDescriptorBufferInfo shield_upload(VkExec *ex, const void *src, uint32_t bytes) {
    VkDescriptorBufferInfo d = {.range = bytes};
    memcpy(scratch(ex, bytes, &d.buffer, &d.offset), src, bytes);
    return d;
}

// Bind the original material with its additional clip-position export. The indexed
// draw following this function uses the same vertex/index bindings and dynamic state.
static int retain_submitted_pose(VkExec *ex, VkUsnapArena *arena) {
    if (!arena) return 0;
    CbRes *r = cb_res(ex);
    for (unsigned i = 0; i < r->motion_arena_count; ++i)
        if (r->motion_arenas[i] == arena) return 1;
    if (r->motion_arena_count == sizeof r->motion_arenas / sizeof *r->motion_arenas) return 0;
    vk_usnap_retain(arena);
    r->motion_arenas[r->motion_arena_count++] = arena;
    return 1;
}

static VkPipeline choose_motion_pipeline(VkExec *ex, IndexedMotion *indexed, VkPipeState *state, const VkPipeInfo **selected) {
    ShieldDraw *p = indexed->packet = shield_capture(ex, indexed->draw, state);
    if (!p) return VK_NULL_HANDLE;
    DrawCtx *cx = ex->dc;
    const uint64_t frame = vk_dlaa_scene_frame();
    const ShieldFrame *last = &shield_frames[(frame & 1) ^ 1];
    if (!shield_had_scene || shield_last_frame + 1 != frame || last->frame + 1 != frame ||
        shield_last_depth != p->depth || shield_width != ex->pass_w || shield_height != ex->pass_h) return 0;
    const ShieldDraw *prev = shield_previous(last, p);
    if (!prev && !p->sail) return 0;
    const unsigned target = ex->motion_attachment - 1;
    VkPipeState s = *state;
    uint32_t extra = gfx_shader_outputs(p->state.vs, NULL) & ~gfx_shader_outputs(s.vs, NULL);
    if (!extra || (extra & (extra - 1))) return 0;
    s.fs = vk_motion_material(cx->motion_material_fs, __builtin_ctz(extra), target);
    s.vs = p->state.vs;
    s.chmask.mask |= 15u << (4 * target);
    if (!s.fs || s.color.logic_op != NVN_LOGIC_OP_COPY) return 0;
    const VkPipeInfo *info = NULL;
    VkPipeline pipe = vk_pipeline_optional(&s, &info);
    if (!pipe || !info) return 0;
    if (p->sail) {
        uint64_t bytes = (uint64_t)p->vertex_count * 16;
        p->sail_positions = acquire_sail_buffer(bytes);
        if (!p->sail_positions) return 0;
        cx->sail_buffers[1] = (VkDescriptorBufferInfo){p->sail_positions->buffer, 0, bytes};
        retain_sail_submission(p->sail_positions, ex->fence);
        if (prev && prev->direct && prev->sail_positions && prev->vertex_count == p->vertex_count) {
            cx->sail_buffers[0] = (VkDescriptorBufferInfo){prev->sail_positions->buffer, 0, bytes};
            retain_sail_submission(prev->sail_positions, ex->fence);
        } else {
            uint32_t zero = 0;
            cx->sail_buffers[0] = shield_upload(ex, &zero, sizeof zero);
        }
        indexed->direct = MOTION_BIND_SAIL;
        *state = s;
        *selected = info;
        return pipe;
    }
    memset(cx->mo_ovr, 0, sizeof cx->mo_ovr);
    const GfxShaderRes *ubo;
    int count = gfx_shader_resources(s.vs, GFX_RES_UBO, &ubo);
    int retained = retain_submitted_pose(ex, prev->pose_arena);
    for (int i = 0; i < count; ++i) {
        int slot = ubo[i].slot;
        if (slot < 18) continue;
        int source = slot - 15;
        if (source > 16 || !prev->bank[source].bytes) return 0;
        // Every shape sharing a submitted pose can read the same previous GPU uniform.
        cx->mo_ovr[NVN_STAGE_VS][slot] = retained && prev->submitted[source].buffer ? prev->submitted[source] :
            shield_upload(ex, pose_bank(prev, source), prev->bank[source].bytes);
    }
    *state = s;
    *selected = info;
    indexed->direct = MOTION_BIND_ORIGINAL;
    return pipe;
}

static void free_motion_packet(ShieldDraw *p) {
    if (p) {
        release_motion_mesh(p->mesh);
        release_sail_buffer(p->sail_positions);
        free(p->data);
    }
    free(p);
}

static void player_mesh_shutdown(void) {
    for (unsigned i = 0; i < SAIL_BUFFERS; ++i) {
        SailBuffer *b = sail_buffers + i;
        if (b->buffer) vmaDestroyBuffer(vk_ctx()->vma, b->buffer, b->allocation);
        b->buffer = VK_NULL_HANDLE;
    }
    if (player_mesh.buffer) vmaDestroyBuffer(vk_ctx()->vma, player_mesh.buffer, player_mesh.allocation);
    for (unsigned i = 0; i < player_mesh.count; ++i) free(player_mesh.entries[i].bytes);
    memset(&player_mesh, 0, sizeof player_mesh);
    for (unsigned f = 0; f < 2; ++f) {
        release_motion_arenas(&shield_frames[f]);
        for (unsigned i = 0; i < sizeof shield_frames[f].compact / sizeof *shield_frames[f].compact; ++i)
            free(shield_frames[f].compact[i].data);
        for (unsigned i = 0; i < SHIELD_DRAWS; ++i) free_motion_packet(shield_frames[f].draws[i]);
    }
    free_motion_packet(dc_main.motion_packet);
    dc_main.motion_packet = NULL;
    for (DrawCtx *ctx = prepared_contexts; ctx; ctx = ctx->prep_next_context) {
        free_motion_packet(ctx->motion_packet);
        ctx->motion_packet = NULL;
    }
    memset(shield_frames, 0, sizeof shield_frames);
    shield_had_scene = 0;
}

static int motion_geometry_uploaded(unsigned id) {
    if (!id) return 0;
    unsigned i = id - 1;
    if (player_mesh.entries[i].uploaded) return 1;
    if (!player_mesh.attempted) {
        player_mesh.attempted = 1;
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = PLAYER_MESH_BYTES,
                                 .usage = VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT};
        VmaAllocationCreateInfo ai = {.usage = VMA_MEMORY_USAGE_AUTO,
                                      .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT,
                                      .flags = VMA_ALLOCATION_CREATE_MAPPED_BIT | VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT};
        VmaAllocationInfo info;
        if (vmaCreateBuffer(vk_ctx()->vma, &bi, &ai, &player_mesh.buffer, &player_mesh.allocation, &info) == VK_SUCCESS)
            player_mesh.mapped = info.pMappedData;
    }
    if (!player_mesh.mapped) return 0;
    unsigned offset = (player_mesh.used + 15u) & ~15u;
    unsigned size = player_mesh.entries[i].size;
    if (size > PLAYER_MESH_BYTES - offset) return 0;
    memcpy(player_mesh.mapped + offset, player_mesh.entries[i].bytes, size);
    player_mesh.entries[i].offset = offset;
    player_mesh.entries[i].uploaded = 1;
    player_mesh.used = offset + size;
    return 1;
}

// Bones and camera constants often serve several shapes. The source packets stay
// immutable for this resolve and scratch descriptors live in this command buffer.
typedef struct {
    const void *data;
    VkDescriptorBufferInfo buffer;
} PoseUpload;

static int shield_emit(VkExec *ex, ShieldDraw *p, const ShieldDraw *prev, uint32_t w, uint32_t h, PoseUpload uploads[32]) {
    VkPipeState state = p->state;
    memset(state.color_fmt, 0, sizeof state.color_fmt);
    state.color_fmt[0] = NVN_FORMAT_RG16F;
    state.chmask.mask = 3;
    state.feedback = state.color.logic_op = 0;
    state.ds.dw = 0;
    // Match the final visible depth, including holes in the depth-writing silhouette.
    state.ds.df = NVN_DEPTH_FUNC_EQUAL;
    int pending = 0;
    const VkPipeInfo *info = NULL;
    VkPipeline pipe = vk_pipeline_graphics_async(&state, &info, &pending, 0);
    if (pending || !pipe || !info || info->pool || info->n_bindings > MAX_BINDINGS) return 0;
    VkDescriptorBufferInfo inputs[MAX_BINDINGS];
    VkWriteDescriptorSet writes[MAX_BINDINGS];
    float screen[4] = {(float)w, (float)h, p->viewport.x, p->viewport.y - h};
    uint8_t support[SUPPORT_BYTES];
    support_fill(support, p->support[0], p->support[1], p->support[2]);
    for (uint32_t i = 0; i < info->n_bindings; ++i) {
        const VkPipeBinding *b = info->bindings + i;
        const void *data;
        uint32_t bytes;
        PoseUpload *shared = NULL;
        VkDescriptorBufferInfo submitted = {0};
        if (b->type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER || b->count > 1) return 0;
        if (b->kind == VK_PIPE_SUPPORT) {
            data = support;
            bytes = sizeof support;
        } else if (b->kind != GFX_RES_UBO)
            return 0;
        else if (nvn_stage_of(b->stage) == NVN_STAGE_FS) {
            data = screen;
            bytes = sizeof screen;
        } else {
            int slot = b->res->slot;
            const ShieldDraw *source = p;
            if (slot >= 18) {
                slot -= 15;
                source = prev;
            }
            if (slot < 0 || slot > 16 || !source->bank[slot].bytes) return 0;
            ShieldSlice bank = source->bank[slot];
            submitted = source->submitted[slot];
            data = pose_bank(source, slot);
            bytes = bank.bytes;
            if (bytes >= 512) shared = &uploads[b->res->slot];
        }
        if (submitted.buffer) {
            inputs[i] = submitted;
        } else if (shared && shared->buffer.range == bytes &&
            (data == shared->data || !memcmp(data, shared->data, bytes))) {
            inputs[i] = shared->buffer;
        } else {
            inputs[i] = shield_upload(ex, data, bytes);
            if (shared) *shared = (PoseUpload){data, inputs[i]};
        }
        writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                                           .dstBinding = b->binding,
                                           .descriptorCount = 1,
                                           .descriptorType = b->type,
                                           .pBufferInfo = inputs + i};
    }
    VkCommandBuffer cb = ex->cb;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vk_pipeline_set_dynamic(cb, &state);
    vkCmdSetViewportWithCount(cb, 1, &p->viewport);
    vkCmdSetScissorWithCount(cb, 1, &p->scissor);
    vkCmdSetDepthBias(cb, p->bias[0], p->bias[1], p->bias[2]);
    for (uint32_t set = 0, first = 0; first < info->n_bindings && set < 2; ++set) {
        uint32_t end = first;
        while (end < info->n_bindings && (info->n_sets < 2 || info->bindings[end].set == set))
            ++end;
        if (end == first) continue;
        if (set ? info->push1 : info->push)
            rec_push(vk_pipeline_push_fn(), cb, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, set, end - first,
                     writes + first);
        else {
            VkDescriptorSet ds = alloc_set(ex, set ? info->set_layout1 : info->set_layout);
            for (uint32_t i = first; i < end; ++i)
                writes[i].dstSet = ds;
            vkUpdateDescriptorSets(vk_ctx()->device, end - first, writes + first, 0, NULL);
            vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, info->layout, set, 1, &ds, 0, NULL);
        }
        first = end;
    }
    int uploaded = motion_geometry_uploaded(p->geometry_id);
    const uint8_t *geometry = geometry_bytes(p);
    VkDeviceSize mesh_offset = uploaded ? player_mesh.entries[p->geometry_id - 1].offset : 0;
    MoVb vb = {0};
    for (unsigned i = 0; i < 17; ++i) {
        vb.b[i] = Z.zbuf;
        vb.sz[i] = ZERO_BYTES;
        if (i == 16) continue;
        vb.str[i] = state.vstream[i].stride;
        ShieldSlice v = p->vertex[i];
        if (v.bytes && uploaded) {
            vb.b[i] = player_mesh.buffer;
            vb.o[i] = mesh_offset + v.offset;
            vb.sz[i] = v.bytes;
        } else if (v.bytes) {
            VkDescriptorBufferInfo u = shield_upload(ex, geometry + v.offset, v.bytes);
            vb.b[i] = u.buffer;
            vb.o[i] = u.offset;
            vb.sz[i] = u.range;
        }
    }
    vkCmdBindVertexBuffers2(cb, 0, 17, vb.b, vb.o, vb.sz, vk_pipeline_vertex_input_dynamic() ? NULL : vb.str);
    VkIndexType type = p->draw.itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32;
    if (uploaded)
        vkCmdBindIndexBuffer(cb, player_mesh.buffer, mesh_offset + p->indices.offset, type);
    else
        bind_index(ex, geometry + p->indices.offset, p->indices.bytes, type);
    vkCmdDrawIndexed(cb, p->draw.count, 1, 0, p->draw.base_vertex, 0);
    return 1;
}

int vk_shield_resolve(VkExec *ex, uint64_t camera, VkImage depth, VkImageView zv, VkImageView mv, uint32_t w,
                      uint32_t h, int reset, int original) {
    if (!motion_owner_enabled()) return 0;
    uint64_t frame = vk_dlaa_scene_frame();
    ShieldFrame *now = &shield_frames[frame & 1], *last = &shield_frames[(frame & 1) ^ 1];
    unsigned written = 0, cross = 0, matched = 0;
    // The scene hook drains earlier recording groups. Use the original stream order for coplanar ties.
    if (!reset && shield_had_scene && shield_last_frame + 1 == frame && now->frame == frame &&
        last->frame == frame - 1 && shield_width == w && shield_height == h) {
        ShieldDraw *sorted[SHIELD_DRAWS];
        unsigned n = 0;
        for (unsigned i = 0; i < now->count; ++i) {
            ShieldDraw *p = now->draws[i];
            if ((now->overflow | last->overflow) & (1u << motion_group(p->owner.kind))) continue;
            if (!p->issued || p->camera != camera || p->depth != depth) continue;
            unsigned j = n++;
            while (j && (sorted[j - 1]->fence > p->fence ||
                         (sorted[j - 1]->fence == p->fence && sorted[j - 1]->order > p->order))) {
                sorted[j] = sorted[j - 1];
                --j;
            }
            sorted[j] = p;
        }
        PoseUpload uploads[32] = {0};
        for (unsigned i = 0; i < n; ++i) {
            ShieldDraw *p = sorted[i];
            const ShieldDraw *q = shield_previous(last, p);
            if (p->sail || !q || (original && p->direct)) continue;
            if (!matched++) {
                VkRenderingAttachmentInfo color = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
                                                   .imageView = mv,
                                                   .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
                                                   .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
                                                   .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
                VkRenderingAttachmentInfo z = color;
                z.imageView = zv;
                VkRenderingInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
                                      .renderArea = {{0, 0}, {w, h}},
                                      .layerCount = 1,
                                      .colorAttachmentCount = 1,
                                      .pColorAttachments = &color,
                                      .pDepthAttachment = &z};
                vkCmdBeginRendering(ex->cb, &ri);
            }
            if (shield_emit(ex, p, q, w, h, uploads)) {
                ++written;
                cross += p->fence != ex->fence;
            }
        }
        if (written) {
            // The history slot can roll over before this command buffer finishes reading it.
            ShieldFrame *used[] = {now, last};
            for (unsigned j = 0; j < 2; ++j) {
                for (unsigned i = 0; i < used[j]->arena_count; ++i) {
                    VkUsnapArena *arena = used[j]->arenas[i];
                    vk_usnap_retain(arena);
                    vk_completion_add(ex->fence, vk_usnap_release, arena);
                }
            }
        }
        if (matched) {
            vkCmdEndRendering(ex->cb);
            vk_exec_draw_new_cb();
            ex->dirty = VK_EXEC_DIRTY_ALL;
            ex->recorded += written + 2;
        }
    }
    if (shield_trace() && frame % 60 == 0) {
        plat_mutex_lock(&shield_lock);
        MotionWork work = total_motion_work;
        plat_mutex_unlock(&shield_lock);
        rt_log("motion geometry: frame %llu cumulative compared %.2f MiB captured %.2f MiB exact hits %llu misses %llu "
               "private meshes %llu geometry %.2f ms uniforms %.2f ms",
               (unsigned long long)frame, work.compared / 1048576., work.captured / 1048576.,
               (unsigned long long)work.reused, (unsigned long long)work.misses, (unsigned long long)work.cache_full,
               work.geometry_ns / 1e6, work.uniform_ns / 1e6);
    }
    static int arm_marker = -1;
    if (arm_marker < 0) arm_marker = rt_knob("MOTION_ARM_MARKER", "0");
    if ((shield_trace() && frame % 15 == 0) || (arm_marker && frame % 300 == 0)) {
        unsigned actors[MOTION_GROUPS] = {0}, drawn[MOTION_GROUPS] = {0};
        for (unsigned i = 0; i < now->count; ++i) {
            const ShieldDraw *p = now->draws[i];
            if (!p->issued || p->camera != camera || p->depth != depth) continue;
            unsigned group = motion_group(p->owner.kind);
            actors[group]++;
            drawn[group] += p->direct != 0;
        }
        rt_log("draw velocity: frame %llu accepted %d player original %u/%u equipment original %u/%u reference draws %u rigid original %u/%u npc original %u/%u",
               (unsigned long long)frame, original, drawn[1], actors[1], drawn[0], actors[0], written, drawn[RIGID_GROUP], actors[RIGID_GROUP],
               drawn[NPC_GROUP], actors[NPC_GROUP]);
    }
    if (shield_trace() && (frame % 15 == 0 || written))
        rt_log("shield resolve: frame %llu captures %u matched %u emitted %u across submissions %u reset %d "
               "retained submit arenas %u (%llu KiB), compact uniform blocks %u",
               (unsigned long long)frame, now->frame == frame ? now->count : 0, matched, written, cross, reset,
               now->arena_count, (unsigned long long)(now->arena_bytes >> 10), now->compact_count);
    shield_had_scene = 1;
    shield_last_frame = frame;
    shield_last_camera = camera;
    shield_last_depth = depth;
    shield_width = w;
    shield_height = h;
    return written != 0;
}
