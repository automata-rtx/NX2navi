// Every row contains engine identifiers and counters only. Fixed capacity
// bounds report size and avoids allocations in the recording workers.
enum { VK_FALLBACK_ROWS = 56, VK_FALLBACK_INDEX = 128, VK_FALLBACK_REPORT_BYTES = 28672 };
static const uint8_t fallback_quota[VK_FALLBACK_KIND_COUNT] = {
    [VK_FALLBACK_WRITER_SCOPE] = 32,
    [VK_FALLBACK_STORAGE_PREDECESSOR] = 8,
    [VK_FALLBACK_HISTORICAL_VIEW] = 16,
};
static const char *const writer_gate_names[VK_WRITER_GATE_COUNT] = {
    [VK_WRITER_GATE_NONE] = "not-classified",
    [VK_WRITER_GATE_COMPATIBILITY] = "compatibility-dispatch",
    [VK_WRITER_GATE_UNKNOWN_INVENTORY] = "uncertain-write-inventory",
    [VK_WRITER_GATE_NO_COMPANION] = "no-reflected-companion-writes",
    [VK_WRITER_GATE_WRITE_CLASS] = "unsupported-write-class",
    [VK_WRITER_GATE_GPA] = "finite-gpa-unavailable",
    [VK_WRITER_GATE_EMISSION] = "native-emission-identity",
    [VK_WRITER_GATE_HELPER] = "additional-helper-write",
    [VK_WRITER_GATE_GPA_CAPTURE] = "finite-gpa-capture-missing",
    [VK_WRITER_GATE_ORIGINAL_SHADER] = "original-shader-capture-missing",
    [VK_WRITER_GATE_POOL] = "pooled-writer",
    [VK_WRITER_GATE_INVENTORY] = "shader-write-inventory-incomplete",
    [VK_WRITER_GATE_PASS] = "unexpected-render-pass",
    [VK_WRITER_GATE_DESC_COUNT] = "descriptor-count",
    [VK_WRITER_GATE_DESC_SHAPE] = "writable-array-or-stage",
    [VK_WRITER_GATE_TABLE] = "selected-gpa-table",
    [VK_WRITER_GATE_MISSING_BUFFER] = "storage-buffer-no-original-output",
    [VK_WRITER_GATE_BUFFER_RANGE] = "unbounded-storage-buffer",
    [VK_WRITER_GATE_CARRIER] = "storage-buffer-selected-carrier",
    [VK_WRITER_GATE_AUTHORITY] = "storage-buffer-authority-domain",
    [VK_WRITER_GATE_PLACEMENT] = "storage-buffer-native-placement",
    [VK_WRITER_GATE_IMAGE] = "selected-storage-image",
    [VK_WRITER_GATE_KIND] = "writable-kind",
    [VK_WRITER_GATE_CLAIMS] = "original-claims",
    [VK_WRITER_GATE_ALLOC] = "scope-allocation",
    [VK_WRITER_GATE_ATTACH] = "scope-registry-refused",
    [VK_WRITER_GATE_PART] = "recording-part-unavailable",
    [VK_WRITER_GATE_GRAPHICS] = "graphics-scope-unavailable",
};
typedef struct {
    VkFallbackSite site;
    uint64_t scene, ordinal, count;
} VkFallbackRow;

static const char *const fallback_kind_names[VK_FALLBACK_KIND_COUNT] = {
    "shader-writer-scope", "storage-image-predecessor", "image-copy-native-custody",
    "historical-texture-stand-in", "native-image-unproven-coverage",
};
static PlatMutex fallback_report_lock = PLAT_MUTEX_INIT;
static PlatMutex fallback_snapshot_lock = PLAT_MUTEX_INIT;
static VkFallbackRow fallback_rows[VK_FALLBACK_ROWS];
static uint8_t fallback_index[VK_FALLBACK_INDEX];
static int fallback_report_mode;
static int fallback_report_enabled(void);
static uint64_t fallback_totals[VK_FALLBACK_KIND_COUNT], fallback_overflow[VK_FALLBACK_KIND_COUNT];
static uint64_t fallback_next_frame, fallback_revision, fallback_written_revision = UINT64_MAX;
static uint32_t fallback_rows_used;
static uint8_t fallback_kind_rows[VK_FALLBACK_KIND_COUNT];
static uint64_t fallback_writer_gates[VK_WRITER_GATE_COUNT];
static int fallback_report_started, fallback_final_written;

static int fallback_has_shader(const VkFallbackSite *site) {
    return site->shader_status == VK_FALLBACK_SHADER_DECLARED || site->shader_status == VK_FALLBACK_SHADER_BOUND;
}

static uint64_t fallback_program_key(const VkFallbackSite *site) {
    // The first program serial is still useful for matching the session log,
    // but new serials of one known shader must not consume more report slots.
    return site->kind == VK_FALLBACK_WRITER_SCOPE && fallback_has_shader(site) ? 0 : site->program;
}

static int fallback_site_equal(VkFallbackSite a, VkFallbackSite b) {
    return a.kind == b.kind && fallback_program_key(&a) == fallback_program_key(&b) && a.operation == b.operation &&
        a.format == b.format && a.width == b.width && a.height == b.height && a.depth == b.depth &&
        a.set == b.set && a.binding == b.binding && a.cell == b.cell && a.reason == b.reason &&
        a.shader_stage == b.shader_stage && a.shader_status == b.shader_status && a.writer_gate == b.writer_gate &&
        !memcmp(a.shader_key, b.shader_key, sizeof a.shader_key);
}

static unsigned fallback_site_slot(const VkFallbackSite *site) {
    const uint64_t program = fallback_program_key(site);
    const uint32_t words[] = {site->kind, (uint32_t)program, (uint32_t)(program >> 32),
        site->operation, site->format, site->width, site->height, site->depth, site->set, site->binding,
        site->cell, site->reason, site->shader_stage, site->shader_status, site->writer_gate};
    uint32_t hash = 2166136261u;
    for (unsigned i=0; i<sizeof words/sizeof words[0]; ++i) hash=(hash^words[i])*16777619u;
    if (fallback_has_shader(site))
        for (unsigned i=0; i<sizeof site->shader_key; ++i) hash=(hash^site->shader_key[i])*16777619u;
    return (hash ^ (hash >> 16)) & (VK_FALLBACK_INDEX - 1);
}

void vk_fallback_report_note(VkFallbackSite site, uint64_t scene, uint64_t ordinal) {
    if ((unsigned)site.kind >= VK_FALLBACK_KIND_COUNT || !fallback_report_enabled()) return;
    if (site.writer_gate >= VK_WRITER_GATE_COUNT) site.writer_gate = VK_WRITER_GATE_NONE;
    if (!fallback_quota[site.kind]) {
        __atomic_add_fetch(&fallback_totals[site.kind], 1, __ATOMIC_RELAXED);
        __atomic_add_fetch(&fallback_revision, 1, __ATOMIC_RELAXED);
        return;
    }
    unsigned slot = fallback_site_slot(&site);
    plat_mutex_lock(&fallback_report_lock);
    __atomic_add_fetch(&fallback_totals[site.kind], 1, __ATOMIC_RELAXED);
    if (site.kind == VK_FALLBACK_WRITER_SCOPE) ++fallback_writer_gates[site.writer_gate];
    __atomic_add_fetch(&fallback_revision, 1, __ATOMIC_RELAXED);
    while (fallback_index[slot] && !fallback_site_equal(fallback_rows[fallback_index[slot]-1].site, site))
        slot = (slot + 1) & (VK_FALLBACK_INDEX - 1);
    if (fallback_index[slot]) ++fallback_rows[fallback_index[slot]-1].count;
    else if (fallback_kind_rows[site.kind] < fallback_quota[site.kind]) {
        ++fallback_kind_rows[site.kind];
        fallback_rows[fallback_rows_used] = (VkFallbackRow){site, scene, ordinal, 1};
        fallback_index[slot] = (uint8_t)++fallback_rows_used;
    } else ++fallback_overflow[site.kind];
    plat_mutex_unlock(&fallback_report_lock);
}

static int fallback_report_path(char *out, size_t capacity) {
    const char *setting = cfg_get("NX2NAVI_RENDERER_FALLBACK_LOG");
    const char *main_log = rt_log_path();
    if (setting && *setting) {
        if (!strcmp(setting, "0") || (main_log && !strcmp(setting, main_log))) return 0;
        return snprintf(out, capacity, "%s", setting) < (int)capacity;
    }
    if (!main_log) return 0;
    const char *leaf = main_log + strlen(main_log);
    while (leaf > main_log && leaf[-1] != '/' && leaf[-1] != '\\') --leaf;
    return snprintf(out, capacity, "%.*srenderer-fallbacks.log",
                    (int)(leaf - main_log), main_log) < (int)capacity;
}

static int fallback_report_enabled(void) {
    int mode = __atomic_load_n(&fallback_report_mode, __ATOMIC_ACQUIRE);
    if (!mode) {
        char path[PLAT_PATH_MAX * 3];
        mode = fallback_report_path(path, sizeof path) ? 2 : 1;
        __atomic_store_n(&fallback_report_mode, mode, __ATOMIC_RELEASE);
    }
    return mode == 2;
}

static void fallback_report_save(uint64_t frame, int final) {
    VkFallbackRow rows[VK_FALLBACK_ROWS];
    uint64_t totals[VK_FALLBACK_KIND_COUNT], overflow[VK_FALLBACK_KIND_COUNT], writer_gates[VK_WRITER_GATE_COUNT];
    // The exit snapshot must follow any periodic file replacement in progress.
    // Writers of events never take this lock.
    if (final) plat_mutex_lock(&fallback_snapshot_lock);
    else if (!plat_mutex_trylock(&fallback_snapshot_lock)) return;
    plat_mutex_lock(&fallback_report_lock);
    const uint64_t revision = __atomic_load_n(&fallback_revision, __ATOMIC_RELAXED);
    if (final ? fallback_final_written && revision == fallback_written_revision :
        fallback_final_written || revision == fallback_written_revision || frame < fallback_next_frame) {
        plat_mutex_unlock(&fallback_report_lock);
        plat_mutex_unlock(&fallback_snapshot_lock);
        return;
    }
    uint32_t count = fallback_rows_used;
    memcpy(rows, fallback_rows, count * sizeof *rows);
    for (uint32_t i = 0; i < VK_FALLBACK_KIND_COUNT; ++i)
        totals[i] = __atomic_load_n(&fallback_totals[i], __ATOMIC_RELAXED);
    memcpy(overflow, fallback_overflow, sizeof overflow);
    memcpy(writer_gates, fallback_writer_gates, sizeof writer_gates);
    fallback_next_frame = frame + 300;
    plat_mutex_unlock(&fallback_report_lock);

    char path[PLAT_PATH_MAX * 3], text[VK_FALLBACK_REPORT_BYTES];
    int written = 0;
    if (fallback_report_path(path, sizeof path)) {
        size_t used = (size_t)snprintf(text, sizeof text, "Renderer fallback report v2\n"
            "snapshot=%s\n"
            "Native-image unproven coverage reports successful reads of the original image. "
            "Their full extent has no definedness proof.\n", final ? "final" : "periodic");
        for (uint32_t i = 0; i < VK_FALLBACK_KIND_COUNT; ++i) {
            if (!fallback_quota[i])
                used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu totals-only=1\n",
                    fallback_kind_names[i], (unsigned long long)totals[i]);
            else
                used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu unlisted=%llu\n",
                    fallback_kind_names[i], (unsigned long long)totals[i], (unsigned long long)overflow[i]);
        }
        for (uint32_t i = 0; i < VK_WRITER_GATE_COUNT; ++i)
            if (writer_gates[i])
                used += (size_t)snprintf(text + used, sizeof text - used, "shader-writer-gate gate=%s count=%llu\n",
                    writer_gate_names[i], (unsigned long long)writer_gates[i]);
        for (uint32_t i = 0; i < count && sizeof text - used >= 400; ++i) {
            const VkFallbackRow *r = &rows[i];
            const VkFallbackSite *s = &r->site;
            char shader[65] = {0};
            if (fallback_has_shader(s))
                for (unsigned j=0; j<sizeof s->shader_key; ++j)
                    snprintf(shader + 2*j, 3, "%02x", s->shader_key[j]);
            static const char *const states[] = {"no-reflected-stage", "declared", "stage-pending", "stage-unavailable", "key-unavailable", "bound"};
            used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu program=%llu op=%u "
                "set=%u binding=%u cell=%u format=%u extent=%ux%ux%u reason=%u first_scene=%llu first_ordinal=%llu "
                "shader_stage=%u shader=%s shader_status=%s gate=%s\n",
                fallback_kind_names[s->kind], (unsigned long long)r->count, (unsigned long long)s->program,
                s->operation, s->set, s->binding, s->cell, s->format, s->width, s->height, s->depth, s->reason,
                (unsigned long long)r->scene, (unsigned long long)r->ordinal, s->shader_stage,
                shader[0] ? shader : "-", states[s->shader_status],
                s->kind == VK_FALLBACK_WRITER_SCOPE ? writer_gate_names[s->writer_gate] : "-");
        }
        written = plat_file_write_cached(path, text, used);
    }
    if (written) {
        fallback_written_revision = revision;
        fallback_final_written = final;
    }
    plat_mutex_unlock(&fallback_snapshot_lock);
}

void vk_fallback_report_flush(void) {
    if (__atomic_load_n(&fallback_report_started, __ATOMIC_RELAXED) ||
        __atomic_load_n(&fallback_revision, __ATOMIC_RELAXED))
        fallback_report_save(0, 1);
}

static void fallback_report_frame(uint64_t frame) {
    if (!fallback_report_enabled()) return;
    if (!__atomic_exchange_n(&fallback_report_started, 1, __ATOMIC_RELAXED))
        atexit(vk_fallback_report_flush);
    fallback_report_save(frame, 0);
}
