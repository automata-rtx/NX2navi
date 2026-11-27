#include "submission_fixture.h"
#include "nvn_sampler_publication.h"
#include "nvn_texture_pool_publication.h"
#include "third_party/monocypher/monocypher.h"

#include "submission_fixture_digest.inc"

enum {
    SUB_FIX_MAX_SUBMITS = 48, SUB_FIX_MAX_HANDLES = 512,
    SUB_FIX_MAX_COMMAND_BYTES = 16 * 1024 * 1024, SUB_FIX_MAX_SOURCE_BYTES = 8 * 1024 * 1024,
};

enum {
    SUB_FIX_COMMAND_HANDLES = 1u << 0, SUB_FIX_COMMAND_BYTES = 1u << 1,
    SUB_FIX_COMMAND_HANDLE_MISSING = 1u << 2, SUB_FIX_COMMAND_MALFORMED = 1u << 3,
    SUB_FIX_ISSUE_OVERLAP = 1u << 0, SUB_FIX_ISSUE_QUEUE = 1u << 1,
    SUB_FIX_ISSUE_CLOCK = 1u << 2, SUB_FIX_ISSUE_NO_FENCE = 1u << 3,
};

static PlatMutex sub_fix_lock = PLAT_MUTEX_INIT;
typedef struct {
    uint64_t world_us, epochs, first_app;
    unsigned submits;
} SubmissionFixtureWindow;
static struct {
    int initialized, active;
    unsigned count, next, windows;
    SubmissionFixtureWindow window[2];
} sub_fix_config;
static uint64_t sub_fix_overlap_serial;
static uint32_t sub_fix_running;
static uint64_t sub_fix_queue_sequence;
static struct { const queue_t *key; uint64_t role; uint32_t flags; } sub_fix_queues[32];

static _Thread_local struct {
    SubmissionFixtureToken token;
    SubmissionDigest commands;
    crypto_blake2b_ctx source_digest;
    uint64_t overlap, world_us, source_bytes, source_eligible_bytes, command_bytes;
    uint64_t probe_ns, begin_ns;
    unsigned capture_count, captured, unobserved, issue_limits, command_limits;
    unsigned source_overflow, snapshot_status, handles;
} sub_fix;

SubmissionFixtureToken submission_fixture_current(void) { return sub_fix.token; }

void submission_fixture_span(uint64_t base, const void *bytes, uint64_t size) {
    if (!sub_fix.token.guest_submit) return;
    if (size > UINT64_MAX - sub_fix.source_eligible_bytes) {
        sub_fix.source_overflow = 1;
        return;
    }
    sub_fix.source_eligible_bytes += size;
    if (sub_fix.source_overflow) return;
    if (!bytes || !size || size > SUB_FIX_MAX_SOURCE_BYTES - sub_fix.source_bytes) {
        sub_fix.source_overflow = 1;
        return;
    }
    const uint64_t started = kern_now_ns();
    const uint64_t record[] = {UINT64_C(0x5350414e), base, size};
    crypto_blake2b_update(&sub_fix.source_digest, (const uint8_t *)record, sizeof record);
    crypto_blake2b_update(&sub_fix.source_digest, bytes, (size_t)size);
    sub_fix.source_bytes += size;
    sub_fix.probe_ns += kern_now_ns() - started;
}

void submission_fixture_snapshot(unsigned status, unsigned captured, unsigned unobserved) {
    if (!sub_fix.token.guest_submit) return;
    const uint32_t record[] = {UINT32_C(0x534e4150), status, captured, unobserved};
    crypto_blake2b_update(&sub_fix.source_digest, (const uint8_t *)record, sizeof record);
    ++sub_fix.capture_count;
    sub_fix.captured += captured;
    sub_fix.unobserved += unobserved;
    if (status > sub_fix.snapshot_status) sub_fix.snapshot_status = status;
}

static unsigned sub_fix_configure(const char *value, SubmissionFixtureWindow out[2]) {
    for (unsigned i = 0; i < 2; ++i) {
        if (!value || *value < '0' || *value > '9') return 0;
        char *end;
        uint64_t world = strtoull(value, &end, 10);
        if (world > UINT64_C(120000000) || *end != ':' || end[1] < '1' || end[1] > '3' ||
            (i && world < out[i - 1].world_us + UINT64_C(1000000))) return 0;
        out[i] = (SubmissionFixtureWindow){.world_us = world, .epochs = (uint64_t)(end[1] - '0')};
        if (!end[2]) return i + 1;
        if (end[2] != ',') return 0;
        value = end + 3;
    }
    return 0;
}

static int sub_fix_enabled(void) {
    if (!__atomic_load_n(&sub_fix_config.initialized, __ATOMIC_ACQUIRE)) {
        plat_mutex_lock(&sub_fix_lock);
        if (!sub_fix_config.initialized) {
            const char *value = cfg_get("NX2NAVI_SUBMISSION_FIXTURE");
            sub_fix_config.windows = sub_fix_configure(value, sub_fix_config.window);
            sub_fix_config.active = sub_fix_config.windows != 0;
            if (value && !sub_fix_config.active)
                rt_log("submission fixture: expected up to two separated world_us:epochs windows of 1 to 3 app epochs each");
            __atomic_store_n(&sub_fix_config.initialized, 1, __ATOMIC_RELEASE);
        }
        plat_mutex_unlock(&sub_fix_lock);
    }
    return sub_fix_config.active;
}

int submission_fixture_enabled(void) { return sub_fix_enabled(); }

static void sub_fix_queue(const queue_t *key, uint32_t flags, int opened) {
    if (!sub_fix_enabled()) return;
    plat_mutex_lock(&sub_fix_lock);
    size_t free_index = sizeof sub_fix_queues / sizeof sub_fix_queues[0];
    for (size_t i = 0; i < sizeof sub_fix_queues / sizeof sub_fix_queues[0]; ++i) {
        if (sub_fix_queues[i].key == key) {
            sub_fix_queues[i].key = NULL;
            free_index = i;
            break;
        }
        if (!sub_fix_queues[i].key && free_index == sizeof sub_fix_queues / sizeof sub_fix_queues[0])
            free_index = i;
    }
    if (opened) {
        const uint64_t role = ++sub_fix_queue_sequence;
        if (free_index < sizeof sub_fix_queues / sizeof sub_fix_queues[0])
            sub_fix_queues[free_index] = (__typeof__(sub_fix_queues[0])){key, role, flags};
    }
    plat_mutex_unlock(&sub_fix_lock);
}

// Caller holds sub_fix_lock. The pointer is private lookup state; the receipt uses queue init order.
static uint64_t sub_fix_queue_role(const queue_t *key, uint32_t *flags) {
    if (!key) return 0;
    for (size_t i = 0; i < sizeof sub_fix_queues / sizeof sub_fix_queues[0]; ++i)
        if (sub_fix_queues[i].key == key) {
            *flags = sub_fix_queues[i].flags;
            return sub_fix_queues[i].role;
        }
    return 0;
}

static void sub_fix_enter_call(void) {
    if (__atomic_fetch_add(&sub_fix_running, 1, __ATOMIC_ACQ_REL))
        __atomic_add_fetch(&sub_fix_overlap_serial, 1, __ATOMIC_ACQ_REL);
}

static void sub_fix_present(int enter) {
    if (!sub_fix_enabled()) return;
    if (enter) sub_fix_enter_call();
    else __atomic_fetch_sub(&sub_fix_running, 1, __ATOMIC_ACQ_REL);
}

static void sub_fix_begin(const queue_t *queue, uint64_t submit, int async) {
    if (!sub_fix_enabled()) return;
    sub_fix_enter_call();
    if (async) return;
    const uint64_t app = __atomic_load_n(&gfx_counters.frames, __ATOMIC_ACQUIRE) + 1;
    const int64_t world = frame_step_world_us();
    const uint32_t in_frame = (uint32_t)__atomic_load_n(&nvn_submits_in_frame, __ATOMIC_RELAXED);
    plat_mutex_lock(&sub_fix_lock);
    while (sub_fix_config.next < sub_fix_config.windows) {
        const unsigned window = sub_fix_config.next;
        SubmissionFixtureWindow *w = &sub_fix_config.window[window];
        if (world < 0 || (uint64_t)world < w->world_us || (!w->first_app && in_frame)) break;
        if (!w->first_app) w->first_app = app;
        if (app < w->first_app || app - w->first_app >= w->epochs ||
            sub_fix_config.count == SUB_FIX_MAX_SUBMITS) {
            const int cutoff = sub_fix_config.count == SUB_FIX_MAX_SUBMITS || app < w->first_app;
            rt_log("submission fixture: end window=%u count=%u cutoff=%d last_app=%llu next=%u configured=%u", window,
                   w->submits, cutoff, (unsigned long long)app, window + 1, sub_fix_config.windows);
            sub_fix_config.next = cutoff ? sub_fix_config.windows : window + 1;
        } else {
            ++sub_fix_config.count;
            ++w->submits;
            memset(&sub_fix, 0, sizeof sub_fix);
            uint32_t flags = 0;
            const uint64_t role = sub_fix_queue_role(queue, &flags);
            sub_fix.token = (SubmissionFixtureToken){app, submit, window, (uint32_t)(app - w->first_app), in_frame, flags, role};
            sub_fix.commands.hash = sub_fix.commands.shape = UINT64_C(14695981039346656037);
            crypto_blake2b_init(&sub_fix.source_digest, 16);
            sub_fix.overlap = __atomic_load_n(&sub_fix_overlap_serial, __ATOMIC_ACQUIRE);
            if (!role) sub_fix.issue_limits |= SUB_FIX_ISSUE_QUEUE;
            if (__atomic_load_n(&sub_fix_running, __ATOMIC_ACQUIRE) != 1)
                sub_fix.issue_limits |= SUB_FIX_ISSUE_OVERLAP;
            sub_fix.world_us = (uint64_t)world;
            sub_fix.begin_ns = kern_now_ns();
            break;
        }
    }
    plat_mutex_unlock(&sub_fix_lock);
}

static void sub_fix_prepared(const uint64_t *handles, int n) {
    if (!sub_fix.token.guest_submit) return;
    const uint64_t began = kern_now_ns();
    sub_fix.handles = n > 0 ? (unsigned)n : 0;
    if (n < 0 || n > SUB_FIX_MAX_HANDLES) sub_fix.command_limits |= SUB_FIX_COMMAND_HANDLES;
    else for (int i = 0; i < n; ++i) {
        const uint64_t size = nvn_handle_bytes(handles[i]);
        if (!size) sub_fix.command_limits |= SUB_FIX_COMMAND_HANDLE_MISSING;
        if (size > UINT64_MAX - sub_fix.command_bytes) {
            sub_fix.command_limits |= SUB_FIX_COMMAND_BYTES;
            continue;
        }
        sub_fix.command_bytes += size;
        if (sub_fix.command_bytes > SUB_FIX_MAX_COMMAND_BYTES) sub_fix.command_limits |= SUB_FIX_COMMAND_BYTES;
        if (!sub_fix.command_limits && !sub_fix_record(&sub_fix.commands, nvn_op_first(handles[i]), size))
            sub_fix.command_limits |= SUB_FIX_COMMAND_MALFORMED;
    }
    sub_fix.probe_ns += kern_now_ns() - began;
}

static void sub_fix_end(const queue_t *queue, uint64_t fence) {
    if (sub_fix.token.guest_submit) {
        const uint64_t ended = kern_now_ns();
        const SubmissionFixtureToken at = sub_fix.token;
        const SubmissionDigest d = sub_fix.commands;
        uint64_t source[2];
        crypto_blake2b_final(&sub_fix.source_digest, (uint8_t *)source);
        uint32_t flags = 0;
        plat_mutex_lock(&sub_fix_lock);
        const uint64_t role = sub_fix_queue_role(queue, &flags);
        plat_mutex_unlock(&sub_fix_lock);
        unsigned issue = sub_fix.issue_limits;
        if (!role || role != at.queue_role || flags != at.queue_flags) issue |= SUB_FIX_ISSUE_QUEUE;
        if (at.app_epoch != __atomic_load_n(&gfx_counters.frames, __ATOMIC_ACQUIRE) + 1) issue |= SUB_FIX_ISSUE_CLOCK;
        if (sub_fix.overlap != __atomic_load_n(&sub_fix_overlap_serial, __ATOMIC_ACQUIRE)) issue |= SUB_FIX_ISSUE_OVERLAP;
        if (!fence) issue |= SUB_FIX_ISSUE_NO_FENCE;
        rt_log("submission fixture: row app=%llu guest=%llu window=%u relative=%u index=%u queue=%llu queue_flags=%u world_us=%llu "
               "invalid=%d ops=%u shape=%016llx commands=%016llx unavailable=%u draws=%u producers=%u "
               "reports=%u conditions=%u events=%u snapshot=%u captures=%u captured=%u unobserved=%u "
               "source_bytes=%llu source_digest=%016llx%016llx source_overflow=%u issued=%d total_ns=%llu probe_ns=%llu "
               "issue_limits=%u command_limits=%u handles=%u command_bytes=%llu command_scanned_bytes=%llu source_eligible_bytes=%llu",
               (unsigned long long)at.app_epoch, (unsigned long long)at.guest_submit, at.window, at.relative_app, at.in_frame,
               (unsigned long long)at.queue_role, at.queue_flags, (unsigned long long)sub_fix.world_us,
               !!(issue || sub_fix.command_limits), d.ops,
               (unsigned long long)d.shape, (unsigned long long)d.hash, d.unavailable, d.draws, d.producers,
               d.reports, d.conditions, d.events, sub_fix.snapshot_status, sub_fix.capture_count, sub_fix.captured,
               sub_fix.unobserved, (unsigned long long)sub_fix.source_bytes, (unsigned long long)source[0],
               (unsigned long long)source[1], sub_fix.source_overflow, fence != 0,
               (unsigned long long)(ended - sub_fix.begin_ns), (unsigned long long)sub_fix.probe_ns,
               issue, sub_fix.command_limits, sub_fix.handles, (unsigned long long)sub_fix.command_bytes,
               (unsigned long long)d.bytes, (unsigned long long)sub_fix.source_eligible_bytes);
        // Byte collection and renderer issue are independent witnesses.
        submission_fixture_output_end(at, issue ? 0 : fence);
        sub_fix.token = (SubmissionFixtureToken){0};
    }
    if (sub_fix_config.active) __atomic_fetch_sub(&sub_fix_running, 1, __ATOMIC_ACQ_REL);
}
