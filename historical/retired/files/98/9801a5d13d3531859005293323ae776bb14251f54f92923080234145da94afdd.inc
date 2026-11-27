// Every row contains engine identifiers and counters only. Fixed capacity
// bounds report size and avoids allocations in the recording workers.
enum { VK_FALLBACK_ROWS = 48, VK_FALLBACK_INDEX = 128, VK_FALLBACK_REPORT_BYTES = 24576 };
typedef struct {
    VkFallbackSite site;
    uint64_t scene, ordinal, count;
} VkFallbackRow;

static const char *const fallback_kind_names[VK_FALLBACK_KIND_COUNT] = {
    "shader-writer-scope", "storage-image-predecessor", "image-copy-native-custody",
    "historical-texture-stand-in", "native-image-unproven-coverage",
};
static PlatMutex fallback_report_lock = PLAT_MUTEX_INIT;
static VkFallbackRow fallback_rows[VK_FALLBACK_ROWS];
static uint8_t fallback_index[VK_FALLBACK_INDEX];
static int fallback_report_mode;
static int fallback_report_enabled(void);
static uint64_t fallback_totals[VK_FALLBACK_KIND_COUNT], fallback_overflow[VK_FALLBACK_KIND_COUNT];
static uint64_t fallback_next_frame, fallback_revision, fallback_written_revision = UINT64_MAX;
static uint32_t fallback_rows_used;
static int fallback_report_started, fallback_writing;

static int fallback_site_equal(VkFallbackSite a, VkFallbackSite b) {
    return a.kind == b.kind && a.program == b.program && a.operation == b.operation &&
        a.format == b.format && a.width == b.width && a.height == b.height && a.depth == b.depth &&
        a.set == b.set && a.binding == b.binding && a.cell == b.cell && a.reason == b.reason &&
        a.shader_stage == b.shader_stage && a.shader_status == b.shader_status &&
        !memcmp(a.shader_key, b.shader_key, sizeof a.shader_key);
}

static unsigned fallback_site_slot(const VkFallbackSite *site) {
    const uint32_t words[] = {site->kind, (uint32_t)site->program, (uint32_t)(site->program >> 32),
        site->operation, site->format, site->width, site->height, site->depth, site->set, site->binding,
        site->cell, site->reason, site->shader_stage, site->shader_status};
    uint32_t hash = 2166136261u;
    for (unsigned i=0; i<sizeof words/sizeof words[0]; ++i) hash=(hash^words[i])*16777619u;
    if (site->shader_status == VK_FALLBACK_SHADER_DECLARED)
        for (unsigned i=0; i<sizeof site->shader_key; ++i) hash=(hash^site->shader_key[i])*16777619u;
    return (hash ^ (hash >> 16)) & (VK_FALLBACK_INDEX - 1);
}

void vk_fallback_report_note(VkFallbackSite site, uint64_t scene, uint64_t ordinal) {
    if ((unsigned)site.kind >= VK_FALLBACK_KIND_COUNT || !fallback_report_enabled()) return;
    unsigned slot = fallback_site_slot(&site);
    plat_mutex_lock(&fallback_report_lock);
    ++fallback_totals[site.kind];
    ++fallback_revision;
    while (fallback_index[slot] && !fallback_site_equal(fallback_rows[fallback_index[slot]-1].site, site))
        slot = (slot + 1) & (VK_FALLBACK_INDEX - 1);
    if (fallback_index[slot]) ++fallback_rows[fallback_index[slot]-1].count;
    else if (fallback_rows_used < VK_FALLBACK_ROWS) {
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
    uint64_t totals[VK_FALLBACK_KIND_COUNT], overflow[VK_FALLBACK_KIND_COUNT];
    plat_mutex_lock(&fallback_report_lock);
    if (fallback_writing || fallback_revision == fallback_written_revision || (!final && frame < fallback_next_frame)) {
        plat_mutex_unlock(&fallback_report_lock);
        return;
    }
    uint32_t count = fallback_rows_used;
    uint64_t revision = fallback_revision;
    memcpy(rows, fallback_rows, count * sizeof *rows);
    memcpy(totals, fallback_totals, sizeof totals);
    memcpy(overflow, fallback_overflow, sizeof overflow);
    fallback_next_frame = frame + 300;
    fallback_writing = 1;
    plat_mutex_unlock(&fallback_report_lock);

    char path[PLAT_PATH_MAX * 3], text[VK_FALLBACK_REPORT_BYTES];
    int written = 0;
    if (fallback_report_path(path, sizeof path)) {
        size_t used = (size_t)snprintf(text, sizeof text, "Renderer fallback report v1\n"
            "Native-image unproven coverage reports successful reads of the original image. "
            "Their full extent has no definedness proof.\n");
        for (uint32_t i = 0; i < VK_FALLBACK_KIND_COUNT; ++i)
            used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu unlisted=%llu\n",
                fallback_kind_names[i], (unsigned long long)totals[i], (unsigned long long)overflow[i]);
        for (uint32_t i = 0; i < count && sizeof text - used >= 400; ++i) {
            const VkFallbackRow *r = &rows[i];
            const VkFallbackSite *s = &r->site;
            char shader[65] = {0};
            if (s->shader_status == VK_FALLBACK_SHADER_DECLARED)
                for (unsigned j=0; j<sizeof s->shader_key; ++j)
                    snprintf(shader + 2*j, 3, "%02x", s->shader_key[j]);
            static const char *const states[] = {"no-reflected-stage", "declared", "stage-pending", "stage-unavailable", "key-unavailable"};
            used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu program=%llu op=%u "
                "set=%u binding=%u cell=%u format=%u extent=%ux%ux%u reason=%u first_scene=%llu first_ordinal=%llu "
                "shader_stage=%u shader=%s shader_status=%s\n",
                fallback_kind_names[s->kind], (unsigned long long)r->count, (unsigned long long)s->program,
                s->operation, s->set, s->binding, s->cell, s->format, s->width, s->height, s->depth, s->reason,
                (unsigned long long)r->scene, (unsigned long long)r->ordinal, s->shader_stage,
                shader[0] ? shader : "-", states[s->shader_status]);
        }
        written = plat_file_write_cached(path, text, used);
    }
    plat_mutex_lock(&fallback_report_lock);
    if (written) fallback_written_revision = revision;
    fallback_writing = 0;
    plat_mutex_unlock(&fallback_report_lock);
}

static void fallback_report_shutdown(void) {
    fallback_report_save(0, 1);
}

static void fallback_report_frame(uint64_t frame) {
    if (!fallback_report_enabled()) return;
    if (!fallback_report_started) {
        fallback_report_started = 1;
        atexit(fallback_report_shutdown);
    }
    fallback_report_save(frame, 0);
}
