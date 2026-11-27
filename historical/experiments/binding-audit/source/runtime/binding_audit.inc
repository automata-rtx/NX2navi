// Sample work in the replay's main draw context. Each site has its own randomized countdown
// so periodic draw order does not always select the same material. Nothing is written during play.
enum { AUDIT_BIND, AUDIT_ROW, AUDIT_CPU_TEXTURE, AUDIT_SITES, AUDIT_CAPACITY = 65536 };
typedef struct {
    uint64_t begin, end, scene, ordinal, program;
    uint32_t frame, thread, site, flags, subject, result;
} BindAuditRow;
_Static_assert(sizeof(BindAuditRow) == 64, "binding audit record");
static BindAuditRow audit_rows[AUDIT_CAPACITY];
static uint32_t audit_ready[AUDIT_CAPACITY], audit_count;
static int audit_enabled;
static const char *audit_path;
static _Thread_local uint32_t audit_remaining[AUDIT_SITES], audit_random = 0x93bad579;

void bind_audit_window(const char *path, int active) {
    audit_path = path;
    __atomic_store_n(&audit_enabled, active && path && *path, __ATOMIC_RELEASE);
}

static int bind_audit_pick(const VkExec *ex, unsigned site) {
    if (!__atomic_load_n(&audit_enabled, __ATOMIC_ACQUIRE) || ex->dc != &dc_main) return 0;
    if (audit_remaining[site]) { audit_remaining[site]--; return 0; }
    static const unsigned rates[] = {256, 2048, 128};
    audit_random ^= audit_random << 13;
    audit_random ^= audit_random >> 17;
    audit_random ^= audit_random << 5;
    audit_remaining[site] = (audit_random % (2 * rates[site] - 1));
    return 1;
}

static BindAuditRow bind_audit_start(VkExec *ex, unsigned site, uint32_t subject) {
    RcRegistryPosition at = vk_exec_resource_position();
    BindAuditRow row = {.scene=at.scene, .ordinal=at.ordinal, .site=site, .subject=subject,
                        .program=ex->prog ? ex->prog->serial : 0, .thread=plat_thread_id(),
                        .frame=__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED)};
    row.begin = kern_now_ns();
    return row;
}

static void bind_audit_end(BindAuditRow *row) {
    if (!row->begin) return;
    if (!row->end) row->end = kern_now_ns();
    uint32_t i = __atomic_fetch_add(&audit_count, 1, __ATOMIC_RELAXED);
    if (i < AUDIT_CAPACITY) {
        audit_rows[i] = *row;
        __atomic_store_n(&audit_ready[i], 1, __ATOMIC_RELEASE);
    }
}

void bind_audit_write(void) {
    __atomic_store_n(&audit_enabled, 0, __ATOMIC_RELEASE);
    if (!audit_path || !*audit_path) return;
    uint32_t count = __atomic_load_n(&audit_count, __ATOMIC_ACQUIRE);
    FILE *f = fopen(audit_path, "wb");
    if (!f) { rt_log("binding audit: output unavailable"); return; }
    const uint32_t header[] = {1, sizeof(BindAuditRow), count, AUDIT_CAPACITY};
    int ok = fwrite(header, sizeof header, 1, f) == 1;
    for (uint32_t i=0; ok && i<count && i<AUDIT_CAPACITY; i++) {
        ok = __atomic_load_n(&audit_ready[i], __ATOMIC_ACQUIRE) && fwrite(&audit_rows[i], sizeof audit_rows[i], 1, f)==1;
    }
    if (fclose(f) != 0) ok = 0;
    rt_log("binding audit: samples=%u complete=%d", count, ok && count<=AUDIT_CAPACITY);
}
