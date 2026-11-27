"""Transfer original raw and mapped claims into the observable result callback."""


def edit(source, before, after):
    if source.count(before) != 1:
        raise ValueError(f'Expected one source anchor: {before[:95]!r}')
    return source.replace(before, after, 1)


TARGET = '''// Counter data and event words span at most two guest pages. Take normalized claims only with all their
// original intervals and the actual recorded host mapping. The conservative canonical guard otherwise remains.
typedef struct {
    uint64_t address, bytes, fence, mapping;
    RcRegistryWrite raw, mapped[2];
    uint32_t count;
} CpuResultTarget;

int mem_cpu_result_write_hold(uint64_t address, uint64_t size, uint64_t mapping, int early);
void mem_cpu_result_write_unlock_protection(int early);

static CpuResultTarget result_target(uint64_t address, uint64_t bytes, uint64_t fence) {
    CpuResultTarget target = {.address = address, .bytes = bytes, .fence = fence, .mapping = mem_mapping_serial()};
    RcInterval intervals[2];
    uint32_t count = 0;
    if (mem_backing_project(address, bytes, intervals, 2, &count) == RC_BACKING_OK && count &&
        mem_mapping_range_unchanged(address, bytes, target.mapping) &&
        resource_effects_buffer_result_take(address, bytes, intervals, count, &target.raw, target.mapped))
        target.count = count;
    else if (!resource_effects_buffer_result_take(address, bytes, NULL, 0, &target.raw, NULL)) {
        resource_effects_buffer_prepare(address, bytes, 1);
        resource_effects_buffers_commit();
    }
    return target;
}

static uint32_t result_writers(const CpuResultTarget *target) { return (target->raw.id != 0) + target->count; }

static void result_ticket_dispose(RcRegistryWrite ticket, uint64_t fence, int written) {
    if (!ticket.id) return;
    RcRegistry *registry = rc_registry_runtime();
    if (!written) rc_registry_write_cancel(registry, ticket);
    else if (rc_registry_write_submit(registry, ticket, fence) != RC_REGISTRY_OK ||
             rc_registry_write_complete(registry, ticket, 1) != RC_REGISTRY_OK)
        rc_registry_write_abandon(registry, ticket, 1);
}

static void result_target_dispose(CpuResultTarget *target, int written, int early) {
    if (written) {
        mem_cpu_result_write_unlock_protection(early);
        vk_guest_written(target->address, target->bytes);
    }
    for (uint32_t i = 0; i < target->count; ++i)
        result_ticket_dispose(target->mapped[i], target->fence, written);
    result_ticket_dispose(target->raw, target->fence, written);
    if (written) mem_read_release();
}

typedef struct {
    CpuResultTarget target;
    volatile uint32_t *val;
    uint32_t mode, value;
} EventWrite;'''


EVENT = '''static int event_result(void *arg, int early) {
    EventWrite *e = arg;
    CpuResultTarget *target = &e->target;
    const int held = mem_cpu_result_write_hold(target->address, target->bytes, target->mapping, early);
    if (!held) return 0;
    if (held > 0) {
        if (vk_sync_effect_late()) __atomic_fetch_add(&late_events, 1, __ATOMIC_RELAXED);
        if (e->mode == NVN_EVENT_SIGNAL_MODE_ADD) __atomic_fetch_add(e->val, e->value, __ATOMIC_RELEASE);
        else __atomic_store_n(e->val, e->value, __ATOMIC_RELEASE);
    }
    result_target_dispose(target, held > 0, early);
    free(e);
    return 1;
}

static void event_cb(void *arg) { (void)event_result(arg, 0); }
static int event_prefix(void *arg) { return event_result(arg, 1); }

static void event_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed; // Only the host callback writes this event word.
    EventWrite *e = arg;
    result_target_dispose(&e->target, 0, 0);
    free(e);
}

'''


COUNTER = '''static void pending_finished(uint64_t addr, uint64_t seq, int wrote);

typedef struct { CpuResultTarget target; uint64_t seq; } CounterWrite;

static int counter_result(void *arg, int early) {
    CounterWrite *counter = arg;
    CpuResultTarget *target = &counter->target;
    const int held = mem_cpu_result_write_hold(target->address, target->bytes, target->mapping, early);
    if (!held) return 0;
    if (held > 0) {
        if (vk_sync_effect_late()) __atomic_fetch_add(&late_counters, 1, __ATOMIC_RELAXED);
        write_counter(target->address, 0);
    }
    pending_finished(target->address, counter->seq, held > 0);
    result_target_dispose(target, held > 0, early);
    free(counter);
    return 1;
}

static void counter_cb(void *arg) { (void)counter_result(arg, 0); }
static int counter_prefix(void *arg) { return counter_result(arg, 1); }

static void counter_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed; // No GPU command writes this result address.
    CounterWrite *counter = arg;
    pending_finished(counter->target.address, counter->seq, 0);
    result_target_dispose(&counter->target, 0, 0);
    free(counter);
}

'''


def rewrite(source, first, last, replacement, start=0):
    at = source.index(first, start)
    return source[:at] + replacement + source[source.index(last, at):]


def xfer(source):
    source = edit(source, '#include "resource_command_effects.h"',
                  '#include "resource_command_effects.h"\n#include "mem_import_backing.h"')
    source = edit(source, 'typedef struct { volatile uint32_t *val; uint32_t mode, value; } EventWrite;', TARGET)
    source = rewrite(source, 'static void event_cb(void *arg)', '// NVNcounterData', EVENT)
    source = rewrite(source, 'static void pending_written(uint64_t addr, uint64_t seq);', '// Reports queued', COUNTER)
    source = edit(source, 'typedef struct { uint64_t addr, seq, frame; volatile uint64_t written; int unknown, type; } Pending;',
                  'typedef struct { uint64_t addr, seq, frame, mapping; volatile uint64_t written, canceled; int unknown, type; } Pending;')
    source = rewrite(source, '// Completion thread: the value of report seq', '// Lookups run on the replay thread', '''static void pending_advance(volatile uint64_t *watermark, uint64_t sequence) {
    uint64_t old = __atomic_load_n(watermark, __ATOMIC_RELAXED);
    while (old < sequence && !__atomic_compare_exchange_n(watermark, &old, sequence, 0,
           __ATOMIC_RELEASE, __ATOMIC_RELAXED)) {}
}

static void pending_finished(uint64_t addr, uint64_t sequence, int wrote) {
    Pending *e = pending_slot(addr, 0);
    if (!e) return;
    if (!wrote) pending_advance(&e->canceled, sequence);
    pending_advance(&e->written, sequence);
}

''')
    source = edit(source, '    __atomic_store_n(&e->written, 0, __ATOMIC_RELEASE);',
                  '    __atomic_store_n(&e->canceled, 0, __ATOMIC_RELAXED);\n    __atomic_store_n(&e->written, 0, __ATOMIC_RELEASE);')
    return install_producers(occlusion(source))


def occlusion(source):
    source = edit(source, '''    uint64_t addr, seq;
    int reset;
    volatile int32_t lost;''', '''    uint64_t addr, seq;
    CpuResultTarget target;
    uint64_t result_value;
    int reset, resolved;
    volatile int32_t lost;''')
    source = edit(source, '''static void oq_cb(void *arg) {
    OqSegment *s = arg;''', '''static void oq_resolve(OqSegment *s) {
    if (s->resolved) return;
    s->resolved = 1;''')
    source = rewrite(source, '        if (s->addr) {\n            if (vk_sync_effect_late())', '// Hands the segment', '''        s->result_value = oq_count;
    }
}

static void oq_dispose(OqSegment *s) {
    if (s->q != &s->first) free(s->q);
    if (s->release_block) free(s->release_block);
}

static int oq_result(void *arg, int early) {
    OqSegment *s = arg;
    // A completed query is immutable. Keep its numeric result if host access needs normal completion.
    oq_resolve(s);
    if (s->addr) {
        CpuResultTarget *target = &s->target;
        const int held = mem_cpu_result_write_hold(target->address, target->bytes, target->mapping, early);
        if (!held) return 0;
        if (held > 0) {
            if (vk_sync_effect_late()) __atomic_fetch_add(&late_counts, 1, __ATOMIC_RELAXED);
            write_counter(s->addr, s->result_value);
        }
        pending_finished(s->addr, s->seq, held > 0);
        result_target_dispose(target, held > 0, early);
    }
    oq_dispose(s);
    return 1;
}

static void oq_cb(void *arg) { (void)oq_result(arg, 0); }
static int oq_prefix(void *arg) { return oq_result(arg, 1); }

static void oq_cancel(void *arg, int may_have_executed) {
    (void)may_have_executed;
    OqSegment *s = arg;
    // A report may own samples from earlier handed parts. Its cancellation alone never frees those query slots.
    if (s->addr) {
        pending_finished(s->addr, s->seq, 0);
        result_target_dispose(&s->target, 0, 0);
    }
    oq_dispose(s);
}

''', source.index('static void oq_resolve'))
    source = edit(source, '    s->addr = addr, s->seq = report_seq, s->reset = reset, s->lost = oq_lost, s->n = oq_nseg;',
                  '    s->addr = addr, s->seq = report_seq, s->reset = reset, s->lost = oq_lost, s->n = oq_nseg;\n'
                  '    if (addr) s->target = result_target(addr, sizeof(NVNcounterData), ex->fence);')
    return edit(source, '    vk_completion_add_result(ex->fence, oq_cb, s);',
                '    vk_completion_add_recorded_result(ex->fence, oq_cb, oq_cancel, s, oq_prefix, result_writers(&s->target));')


def install_producers(source):
    source = edit(source, '''    *e = (EventWrite){p->val, p->mode, p->value};
    resource_effects_buffer_prepare((uint64_t)(uintptr_t)p->val,sizeof(uint32_t),1);
    vk_completion_add_result(ex->fence, event_cb, e);
    resource_effects_buffers_commit();''', '''    *e = (EventWrite){.target = result_target((uintptr_t)p->val, sizeof *p->val, ex->fence),
                      .val = p->val, .mode = p->mode, .value = p->value};
    vk_completion_add_recorded_result(ex->fence, event_cb, event_cancel, e, event_prefix, result_writers(&e->target));''')
    source = rewrite(source, '    resource_effects_buffer_prepare(p->addr,sizeof(NVNcounterData),1);', '\n}', '''    Pending *e = pending_slot(p->addr, 1);
    if (e) e->seq = report_seq, e->frame = cond_frame, e->mapping = mem_mapping_serial(),
           e->unknown = samples, e->type = (int)p->type;
    else LOG_ONCE("vk: a counter report's table neighbourhood is all in flight: conditions on %#llx read memory",
                  (unsigned long long)p->addr);
    if (samples) oq_report(ex, p->addr);
    else {
        CounterWrite *a = malloc(sizeof *a);
        if (!a) rt_fatal("vk: out of memory");
        *a = (CounterWrite){result_target(p->addr, sizeof(NVNcounterData), ex->fence), report_seq};
        vk_completion_add_recorded_result(ex->fence, counter_cb, counter_cancel, a, counter_prefix,
                                          result_writers(&a->target));
    }''')
    anchor = '// 1: *v read, 0: not readable, 2: a samples-passed report not in memory yet (unknown)'
    source = edit(source, anchor, '''static const Pending *pending_current(uint64_t addr) {
    const Pending *e = pending_slot(addr, 0);
    if (!e || __atomic_load_n(&e->canceled, __ATOMIC_ACQUIRE) >= e->seq ||
        !mem_mapping_range_unchanged(addr, sizeof(NVNcounterData), e->mapping)) return NULL;
    return e;
}

''' + anchor)
    source = edit(source, '    const Pending *e = pending_slot(addr, 0);   // the last report to addr decides',
                  '    const Pending *e = pending_current(addr);   // the latest report to this mapping decides')
    return edit(source, 'static int last_type(uint64_t addr) {\n    const Pending *e = pending_slot(addr, 0);',
                'static int last_type(uint64_t addr) {\n    const Pending *e = pending_current(addr);')
