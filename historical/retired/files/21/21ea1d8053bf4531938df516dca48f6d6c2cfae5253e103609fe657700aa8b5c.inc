// Bounded world-frame accounting of the normal named table planner and physical publication.
enum TableCostCause { COST_FULL, COST_REGISTRATION, COST_RETRY, COST_POSITION, COST_WATCH, COST_OTHER, COST_CAUSES };
typedef struct {
    uint64_t frame, calls, named, full, changed, resolved, retry, fallback, current, native, missing, next_cut;
    uint64_t plan_ns, resolve_ns, sample_ns, view_ns, hold_ns, compare_ns, install_ns, publish_ns, vk_ns, total_ns;
    uint64_t seal_ns, marks_ns, wait_ns, current_bind_ns, waits;
    uint64_t compare_cells, installed, writes, writes_vk, flushes, held, frontier, watch_due, attempts[COST_CAUSES], dirty[COST_CAUSES];
    enum TableCostCause cause;
} TextureTableCost;

static _Thread_local TextureTableCost table_cost_frame, *table_cost;

static void table_cost_report(const TextureTableCost *cost) {
    rt_log("resource-core table-cost frame=%llu calls=%llu named=%llu full=%llu changed=%llu resolved=%llu current=%llu native=%llu missing=%llu "
           "retry=%llu fallback=%llu next_cut=%llu frontier=%llu watch_due=%llu compare_cells=%llu installed=%llu held=%llu writes=%llu driver_writes=%llu flushes=%llu",
           (unsigned long long)cost->frame, (unsigned long long)cost->calls, (unsigned long long)cost->named,
           (unsigned long long)cost->full, (unsigned long long)cost->changed, (unsigned long long)cost->resolved,
           (unsigned long long)cost->current, (unsigned long long)cost->native, (unsigned long long)cost->missing,
           (unsigned long long)cost->retry, (unsigned long long)cost->fallback, (unsigned long long)cost->next_cut,
           (unsigned long long)cost->frontier, (unsigned long long)cost->watch_due, (unsigned long long)cost->compare_cells,
           (unsigned long long)cost->installed, (unsigned long long)cost->held, (unsigned long long)cost->writes,
           (unsigned long long)cost->writes_vk, (unsigned long long)cost->flushes);
    rt_log("resource-core table-cost-time frame=%llu total_ns=%llu plan_ns=%llu resolve_ns=%llu sample_ns=%llu "
           "view_ns=%llu hold_ns=%llu compare_ns=%llu install_ns=%llu publish_ns=%llu driver_ns=%llu "
           "seal_ns=%llu marks_ns=%llu wait_ns=%llu waits=%llu current_bind_ns=%llu "
           "full_dirty=%llu/%llu registration_dirty=%llu/%llu retry_dirty=%llu/%llu position_dirty=%llu/%llu watch_dirty=%llu/%llu other_dirty=%llu/%llu",
           (unsigned long long)cost->frame, (unsigned long long)cost->total_ns, (unsigned long long)cost->plan_ns,
           (unsigned long long)cost->resolve_ns, (unsigned long long)cost->sample_ns, (unsigned long long)cost->view_ns,
           (unsigned long long)cost->hold_ns, (unsigned long long)cost->compare_ns, (unsigned long long)cost->install_ns,
           (unsigned long long)cost->publish_ns, (unsigned long long)cost->vk_ns,
           (unsigned long long)cost->seal_ns, (unsigned long long)cost->marks_ns,
           (unsigned long long)cost->wait_ns, (unsigned long long)cost->waits,
           (unsigned long long)cost->current_bind_ns,
           (unsigned long long)cost->dirty[COST_FULL], (unsigned long long)cost->attempts[COST_FULL],
           (unsigned long long)cost->dirty[COST_REGISTRATION], (unsigned long long)cost->attempts[COST_REGISTRATION],
           (unsigned long long)cost->dirty[COST_RETRY], (unsigned long long)cost->attempts[COST_RETRY],
           (unsigned long long)cost->dirty[COST_POSITION], (unsigned long long)cost->attempts[COST_POSITION],
           (unsigned long long)cost->dirty[COST_WATCH], (unsigned long long)cost->attempts[COST_WATCH],
           (unsigned long long)cost->dirty[COST_OTHER], (unsigned long long)cost->attempts[COST_OTHER]);
}

static uint64_t table_cost_begin(void) {
    static int mode;
    static unsigned emitted;
    int state = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!state) {
        state = 1 + (rt_knob("TABLE_COST", "0") == 1);
        __atomic_store_n(&mode, state, __ATOMIC_RELAXED);
    }
    if (state != 2 || __atomic_load_n(&emitted, __ATOMIC_RELAXED) >= 12 || frame_step_world_us() < 0) return 0;
    const uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (table_cost_frame.frame != frame) {
        if (table_cost_frame.calls && __atomic_fetch_add(&emitted, 1, __ATOMIC_RELAXED) < 12)
            table_cost_report(&table_cost_frame);
        table_cost_frame = (TextureTableCost){.frame = frame};
    }
    table_cost = &table_cost_frame;
    table_cost->cause = COST_OTHER;
    table_cost->calls++;
    return kern_now_ns();
}

static void table_cost_end(uint64_t *started) {
    if (!*started) return;
    table_cost->total_ns += kern_now_ns() - *started;
    table_cost = NULL;
}

// Normal telemetry keeps aggregate counts, with one wall-clock window per actual binding.
static uint64_t table_cost_clock(void) { return 0; }
static void table_cost_cause(enum TableCostCause cause) { if (table_cost) table_cost->cause = cause; }
static void table_cost_phase(uint64_t started, uint64_t *result) {
    if (started) *result += kern_now_ns() - started;
}
