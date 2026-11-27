// Sample complete control paths without adding a clock read inside each repaired row.
enum { TABLE_COST_PLAN, TABLE_COST_INSTALL, TABLE_COST_TRACKS };
enum { TABLE_COST_OPEN, TABLE_COST_WATCH, TABLE_COST_BUILD, TABLE_COST_ROWS, TABLE_COST_DRIVER, TABLE_COST_FINISH,
       TABLE_COST_PHASES };
enum { TABLE_COST_SAMPLE_LIMIT = 32768, TABLE_COST_REPORT_LIMIT = 64 };

typedef struct {
    uint64_t samples, rows, empty, full, retry, indirect, changed;
    uint64_t ns[TABLE_COST_PHASES];
} NamedTableCostTotals;

typedef struct {
    uint64_t tick;
    uint32_t rows;
    uint8_t track, phase, full, retry, indirect, changed;
} NamedTableCostProbe;

// Prepared and installed plans share the planning mutex. These totals belong to that serialized lane.
static struct {
    NamedTableCostTotals totals[TABLE_COST_TRACKS];
    uint32_t sequence[TABLE_COST_TRACKS], reports;
    uint64_t window;
    int enabled;
} named_table_cost;

static void named_table_cost_report(uint64_t frame) {
    const uint64_t window = frame / 60;
    if (window == named_table_cost.window || named_table_cost.reports == TABLE_COST_REPORT_LIMIT) return;
    named_table_cost.window = window;
    ++named_table_cost.reports;
    for (unsigned k = 0; k < TABLE_COST_TRACKS; ++k) {
        const NamedTableCostTotals *t = &named_table_cost.totals[k];
        rt_log("named table cost frame=%llu scope=%s samples=%llu rows=%llu empty=%llu full=%llu "
               "retry=%llu indirect=%llu changed=%llu open_ns=%llu watch_ns=%llu build_ns=%llu "
               "row_ns=%llu driver_ns=%llu finish_ns=%llu",
            (unsigned long long)frame, k == TABLE_COST_PLAN ? "plan" : "install",
            (unsigned long long)t->samples, (unsigned long long)t->rows,
            (unsigned long long)t->empty, (unsigned long long)t->full,
            (unsigned long long)t->retry, (unsigned long long)t->indirect, (unsigned long long)t->changed,
            (unsigned long long)t->ns[TABLE_COST_OPEN], (unsigned long long)t->ns[TABLE_COST_WATCH],
            (unsigned long long)t->ns[TABLE_COST_BUILD], (unsigned long long)t->ns[TABLE_COST_ROWS],
            (unsigned long long)t->ns[TABLE_COST_DRIVER], (unsigned long long)t->ns[TABLE_COST_FINISH]);
    }
}

static NamedTableCostProbe named_table_cost_begin(unsigned track) {
    if (!route_cadence_work_capture) return (NamedTableCostProbe){0};
    if (!named_table_cost.enabled) named_table_cost.enabled = rt_knob("NAMED_TABLE_COST", "0") ? 1 : -1;
    if (named_table_cost.enabled < 0 || named_table_cost.totals[track].samples == TABLE_COST_SAMPLE_LIMIT)
        return (NamedTableCostProbe){0};
    uint32_t sequence = named_table_cost.sequence[track] * 1664525u + 1013904223u;
    named_table_cost.sequence[track] = sequence;
    if (sequence >> 25 || frame_step_world_us() < 0) return (NamedTableCostProbe){0};
    named_table_cost_report(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED));
    return (NamedTableCostProbe){.tick = kern_now_ns(), .track = (uint8_t)track};
}

static inline void named_table_cost_phase(NamedTableCostProbe *probe, unsigned next) {
    if (!probe->tick) return;
    const uint64_t now = kern_now_ns();
    named_table_cost.totals[probe->track].ns[probe->phase] += now - probe->tick;
    probe->tick = now;
    probe->phase = (uint8_t)next;
}

static inline void named_table_cost_work(NamedTableCostProbe *probe, const TextureTableRefresh *refresh, int indirect) {
    if (!probe->tick) return;
    probe->rows = refresh->count;
    probe->full = refresh->full;
    probe->indirect = indirect != 0;
    probe->changed = refresh->changed;
}

static void named_table_cost_end(NamedTableCostProbe *probe) {
    if (!probe->tick) return;
    named_table_cost_phase(probe, probe->phase);
    NamedTableCostTotals *t = &named_table_cost.totals[probe->track];
    ++t->samples;
    t->rows += probe->rows;
    t->empty += !probe->rows;
    t->full += probe->full;
    t->retry += probe->retry;
    t->indirect += probe->indirect;
    t->changed += probe->changed;
}
