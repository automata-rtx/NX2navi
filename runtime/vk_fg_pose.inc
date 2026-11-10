// Per-model pose inputs for the Ocarina frame-generation pass. The submit thread owns this state.
// Each catalog entry identifies one complete index range from the local model archive.
#define POSE_ROWS 256
#define POSE_INDEX_BYTES (512u * 1024u)
#define POSE_BYTES (128u * 1024u)
#define POSE_BANKS 5  // c3 through c7
typedef struct {
    uint64_t frame, cam, indices;
    VkImage depth;
    const GfxShader *shader;
    NVNbufferRange vertex[16];
    uint64_t bindings[POSE_BANKS];
    uint32_t size[POSE_BANKS], capacity;
    unsigned char *bytes;
    int seen, selected, ambiguous;
} ActorPose;
typedef struct {
    uint32_t count, width, base, actor;
    unsigned long long hash;
    ActorPose history[2];
} PoseRange;
static PoseRange pose_ranges[POSE_ROWS];
static int pose_count = -1;
static unsigned pose_seen[5], pose_written[5], pose_unreadable, pose_missing;

static int pose_enabled(void) {
    if (pose_count >= 0) return pose_count != 0;
    pose_count = 0;
    const char *path = getenv("NX2NAVI_FG_POSE_CATALOG");
    if (!path || !*path) return 0;
    FILE *f = fopen(path, "r");
    char line[128];
    if (f && fgets(line, sizeof line, f) && !strcmp(line, "NX2NAVI pose catalog 1\n")) {
        while (fgets(line, sizeof line, f)) {
            PoseRange r = {0};
            if (pose_count == POSE_ROWS ||
                sscanf(line, "%u %u %u %llx %u", &r.count, &r.width, &r.base, &r.hash, &r.actor) != 5 ||
                !r.count || (r.width != 2 && r.width != 4) || r.count > POSE_INDEX_BYTES / r.width ||
                r.actor < 1 || r.actor > 4 || (pose_count && pose_ranges[pose_count-1].count > r.count)) {
                pose_count = 0;
                break;
            }
            pose_ranges[pose_count++] = r;
        }
    }
    if (f) fclose(f);
    rt_log("vk_exec: loaded %d animated motion index ranges", pose_count);
    return pose_count != 0;
}

static PoseRange *pose_match(const p_draw_idx *d) {
    uint32_t width = d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? 2u : 4u;
    int lo = 0, hi = pose_count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (pose_ranges[mid].count < (uint32_t)d->count) lo = mid + 1;
        else hi = mid;
    }
    unsigned long long hash = 0;
    int read_indices = 0;
    for (int i = lo; i < pose_count && pose_ranges[i].count == (uint32_t)d->count; ++i) {
        PoseRange *r = &pose_ranges[i];
        if (r->width != width || r->base != (uint32_t)d->base_vertex) continue;
        if (!read_indices) {
            static uint8_t indices[POSE_INDEX_BYTES];
            size_t n = (size_t)d->count * width;
            if (!vk_usnap_read(d->ibuf, n, indices)) { ++pose_unreadable; return NULL; }
            hash = 0xcbf29ce484222325ull;
            for (size_t j = 0; j < n; ++j) hash = (hash ^ indices[j]) * 0x100000001b3ull;
            read_indices = 1;
        }
        if (hash == r->hash) { ++pose_seen[r->actor]; return r; }
    }
    return NULL;
}

static ActorPose *pose_previous(PoseRange *r, VkExec *ex, const p_draw_idx *d, uint64_t frame, uint32_t banks) {
    ActorPose *cur = &r->history[frame & 1], *prev = &r->history[(frame & 1) ^ 1];
    int repeated = cur->seen && cur->frame == frame;
    if (repeated && cur->ambiguous) return NULL;
    if (!repeated) {
        cur->seen = 1;
        cur->frame = frame;
        cur->selected = cur->ambiguous = 0;
    }

    // Unused bindings retain the previous draw's values. Only the shader's vertex inputs identify this mesh.
    NVNbufferRange vertex[16] = {0};
    uint32_t inputs = gfx_shader_inputs(B.st.vs, NULL);
    for (int i = 0; i < 16; ++i) {
        va_st a;
        memcpy(&a, &B.st.vattr[i], sizeof a);
        if ((inputs >> i & 1) && a.fmt && a.stream < 16) vertex[a.stream] = ex->vbuf[a.stream];
    }
    uint32_t size[POSE_BANKS] = {0}, n = 0;
    uint64_t bindings[POSE_BANKS] = {0};
    const uint8_t *part[POSE_BANKS] = {0};
    for (int i = 0; i < POSE_BANKS; ++i) {
        if (!(banks & (1u << (i + 3)))) continue;
        const p_bind_buf *u = &ex->ubo[NVN_STAGE_VS][i];
        VkDescriptorBufferInfo snap;
        if (!u->size || u->size > LIM.ubo_max || u->size > POSE_BYTES - n ||
            !vk_usnap_find(u->addr, u->size, LIM.ubo_align, &snap)) {
            cur->ambiguous = 1;
            ++pose_missing;
            return NULL;
        }
        part[i] = vk_usnap_map() + snap.offset;
        size[i] = (uint32_t)u->size;
        bindings[i] = u->addr;
        n += size[i];
    }
    if (repeated) {
        // The same instance can be submitted again in the same pass. A second instance of this mesh
        // can use another palette, or rewrite a palette at the same address between submissions.
        cur->ambiguous = cur->depth != ex->depth.image || cur->indices != d->ibuf ||
                         memcmp(vertex, cur->vertex, sizeof vertex) || memcmp(size, cur->size, sizeof size) ||
                         memcmp(bindings, cur->bindings, sizeof bindings);
        uint32_t offset = 0;
        for (int i = 0; !cur->ambiguous && i < POSE_BANKS; ++i) {
            if (size[i] && memcmp(cur->bytes + offset, part[i], size[i])) cur->ambiguous = 1;
            offset += size[i];
        }
        return NULL;
    }
    cur->shader = B.st.vs;
    cur->indices = d->ibuf;
    memcpy(cur->vertex, vertex, sizeof vertex);
    memcpy(cur->bindings, bindings, sizeof bindings);
    memcpy(cur->size, size, sizeof size);
    cur->cam = bindings[0];
    cur->depth = ex->depth.image;
    if (n > cur->capacity) {
        uint8_t *larger = realloc(cur->bytes, n);
        if (!larger) { cur->ambiguous = 1; return NULL; }
        cur->bytes = larger;
        cur->capacity = n;
    }
    uint8_t *data = cur->bytes;
    for (int i = 0; i < POSE_BANKS; ++i) {
        if (part[i]) memcpy(data, part[i], cur->size[i]);
        data += cur->size[i];
    }
    return prev->seen && frame && prev->frame == frame - 1 && prev->selected && !prev->ambiguous &&
           prev->shader == cur->shader && prev->indices == cur->indices && cur->vertex[0].address &&
           !memcmp(prev->vertex, cur->vertex, sizeof cur->vertex) &&
           !memcmp(prev->size, cur->size, sizeof cur->size) ? prev : NULL;
}

static void pose_select(uint64_t frame, uint64_t camera, VkImage depth) {
    for (int i = 0; i < pose_count; ++i) {
        ActorPose *p = &pose_ranges[i].history[frame & 1];
        p->selected = p->seen && p->frame == frame && !p->ambiguous && p->cam == camera && p->depth == depth;
    }
    if (frame % 120 == 0) {
        rt_log("vk_exec: animated motion totals, matching/written Link child %u/%u adult %u/%u Navi %u/%u demo %u/%u; "
               "unreadable candidate indices %u, missing pose blocks %u",
               pose_seen[1], pose_written[1], pose_seen[2], pose_written[2], pose_seen[3], pose_written[3],
               pose_seen[4], pose_written[4], pose_unreadable, pose_missing);
    }
}

static void pose_shutdown(void) {
    for (int i = 0; i < pose_count; ++i)
        for (int j = 0; j < 2; ++j) free(pose_ranges[i].history[j].bytes);
    memset(pose_ranges, 0, sizeof pose_ranges);
    pose_count = -1;
}
