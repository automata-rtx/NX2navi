#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    uint32_t count;
    uint8_t full, changed;
} TextureTableRefresh;

static uint64_t clock_ns;
static unsigned clock_calls, reports, options;
static int route_cadence_work_capture, option_on;
static struct { uint64_t frames; } gfx_counters = {2160};
static int rt_knob(const char *name, const char *fallback) {
    assert(!strcmp(name, "NAMED_TABLE_COST") && !strcmp(fallback, "0"));
    ++options;
    return option_on;
}
static int frame_step_world_us(void) { return 0; }
static uint64_t kern_now_ns(void) { ++clock_calls; return clock_ns; }
static void rt_log(const char *format, ...) { assert(format && *format); ++reports; }

#include "../source/runtime/texture_table_cost.inc"

static NamedTableCostProbe next_sample(unsigned track) {
    for (unsigned i = 0; i < 32768; ++i) {
        NamedTableCostProbe p = named_table_cost_begin(track);
        if (p.tick) return p;
    }
    assert(0);
    return (NamedTableCostProbe){0};
}

int main(void) {
    clock_ns = 100;
    NamedTableCostProbe p = named_table_cost_begin(TABLE_COST_PLAN);
    named_table_cost_phase(&p, TABLE_COST_WATCH);
    named_table_cost_end(&p);
    assert(!clock_calls && !options && !reports);

    route_cadence_work_capture = 1;
    p = named_table_cost_begin(TABLE_COST_PLAN);
    named_table_cost_end(&p);
    assert(!clock_calls && options == 1 && !reports);

    // Exercise the opt-in once as a fresh process setting.
    named_table_cost.enabled = 0;
    option_on = 1;
    p = next_sample(TABLE_COST_PLAN);
    assert(clock_calls == 1 && reports == 2);
    TextureTableRefresh r = {.count = 6, .full = 1, .changed = 1};
    named_table_cost_work(&p, &r, 0);
    clock_ns += 10;
    named_table_cost_phase(&p, TABLE_COST_WATCH);
    clock_ns += 18;
    named_table_cost_phase(&p, TABLE_COST_BUILD);
    clock_ns += 25;
    named_table_cost_phase(&p, TABLE_COST_ROWS);
    clock_ns += 52;
    named_table_cost_phase(&p, TABLE_COST_FINISH);
    clock_ns += 5;
    named_table_cost_end(&p);
    NamedTableCostTotals *plan = &named_table_cost.totals[TABLE_COST_PLAN];
    assert(plan->samples == 1 && plan->rows == 6 && plan->full == 1 && plan->changed == 1 && !plan->indirect);
    assert(!plan->retry && !plan->empty);
    assert(plan->ns[TABLE_COST_OPEN] == 10 && plan->ns[TABLE_COST_WATCH] == 18 && plan->ns[TABLE_COST_BUILD] == 25);
    assert(plan->ns[TABLE_COST_ROWS] == 52 && plan->ns[TABLE_COST_FINISH] == 5 && !plan->ns[TABLE_COST_DRIVER]);

    gfx_counters.frames += 60;
    p = next_sample(TABLE_COST_INSTALL);
    assert(reports == 4);
    r = (TextureTableRefresh){0};
    named_table_cost_work(&p, &r, 1);
    clock_ns += 4;
    named_table_cost_phase(&p, TABLE_COST_BUILD);
    clock_ns += 3;
    named_table_cost_phase(&p, TABLE_COST_ROWS);
    clock_ns += 1;
    named_table_cost_phase(&p, TABLE_COST_FINISH);
    clock_ns += 2;
    named_table_cost_end(&p);
    NamedTableCostTotals *install = &named_table_cost.totals[TABLE_COST_INSTALL];
    assert(install->samples == 1 && install->empty == 1 && install->indirect == 1);
    assert(install->ns[TABLE_COST_OPEN] == 4 && install->ns[TABLE_COST_BUILD] == 3 &&
        install->ns[TABLE_COST_ROWS] == 1 && install->ns[TABLE_COST_FINISH] == 2 && !install->ns[TABLE_COST_DRIVER]);

    install->samples = TABLE_COST_SAMPLE_LIMIT;
    unsigned calls = clock_calls;
    p = named_table_cost_begin(TABLE_COST_INSTALL);
    named_table_cost_end(&p);
    assert(clock_calls == calls);
    named_table_cost.reports = TABLE_COST_REPORT_LIMIT;
    named_table_cost_report(gfx_counters.frames + 60);
    assert(reports == 4);
    puts("Named-table timer passed opt-in, disjoint phase accounting, independent install/plan and limits.");
    return 0;
}
