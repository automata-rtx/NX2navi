enum { CPU_PHASE_GATE, CPU_PHASE_SELECT, CPU_PHASE_ACQUIRE, CPU_PHASE_VIEW, CPU_PHASE_FINISH, CPU_PHASE_ISSUE,
       CPU_PHASES };
enum { CPU_PHASE_GATE_MISS, CPU_PHASE_GATE_HIT, CPU_PHASE_SELECT_MISS, CPU_PHASE_UNREADY, CPU_PHASE_RETRY,
       CPU_PHASE_RESIDENT, CPU_PHASE_UPLOAD, CPU_PHASE_RESTORE, CPU_PHASE_OUTCOMES };
static _Thread_local struct {
    uint64_t samples[CPU_PHASES], ns[CPU_PHASES], outcome[CPU_PHASE_OUTCOMES];
    uint64_t reads, adjacent, frame;
    uint32_t picks[3];
} cpu_phase;

static uint64_t cpu_phase_start(unsigned scope) {
    static int mode;
    int on = __atomic_load_n(&mode, __ATOMIC_RELAXED);
    if (!on) {
        on = 1 + !!rt_knob("CPU_SAMPLE_PHASES", "0");
        __atomic_store_n(&mode, on, __ATOMIC_RELAXED);
    }
    if (on != 2 || (++cpu_phase.picks[scope] & 127u)) return 0;
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (cpu_phase.frame / 60 != frame / 60) {
        char line[1024];
        int n = snprintf(line, sizeof line, "resource-core CPU direct phases frame=%llu tid=%u ns/count",
                         (unsigned long long)frame, (unsigned)plat_thread_id());
        for (unsigned i = 0; i < CPU_PHASES; ++i)
            n += snprintf(line + n, sizeof line - n, " %llu/%llu", (unsigned long long)cpu_phase.ns[i],
                          (unsigned long long)cpu_phase.samples[i]);
        n += snprintf(line + n, sizeof line - n, " outcomes");
        for (unsigned i = 0; i < CPU_PHASE_OUTCOMES; ++i)
            n += snprintf(line + n, sizeof line - n, " %llu", (unsigned long long)cpu_phase.outcome[i]);
        snprintf(line + n, sizeof line - n, " issue_members/same_source %llu/%llu",
                 (unsigned long long)cpu_phase.reads, (unsigned long long)cpu_phase.adjacent);
        rt_log("%s", line);
        cpu_phase.frame = frame;
    }
    return kern_now_ns();
}

static uint64_t cpu_phase_lap(uint64_t started, unsigned phase) {
    if (!started) return 0;
    const uint64_t end = kern_now_ns();
    cpu_phase.ns[phase] += end - started;
    ++cpu_phase.samples[phase];
    return end;
}

static void cpu_phase_result(uint64_t started, unsigned result) {
    if (started) ++cpu_phase.outcome[result];
}

static int cpu_phase_same_source(const VkCpuSampleRead *a, const VkCpuSampleRead *b) {
    return a->instance == b->instance && a->upload == b->upload &&
        a->registration == b->registration && a->address == b->address && a->size == b->size &&
        a->mapping == b->mapping && a->protection == b->protection && a->version.id == b->version.id &&
        a->observation.mapping == b->observation.mapping && a->observation.protection == b->observation.protection &&
        a->observation.lineage == b->observation.lineage && a->observation.generation == b->observation.generation;
}

static void cpu_phase_issued_sources(const CpuDrawSample *rows, uint32_t count) {
    const uint32_t examined = count < 16 ? count : 16;
    cpu_phase.reads += examined;
    for (uint32_t i = 1; i < examined; ++i) {
        for (uint32_t j = 0; j < i; ++j) {
            if (!cpu_phase_same_source(&rows[i].read, &rows[j].read)) continue;
            ++cpu_phase.adjacent;
            break;
        }
    }
}
