// Probe-only, disjoint actual draw. Its conservative declaration is intentional so that the ordinary
// opaque reservation, native recording stamp and queue disposition can be tested without touching the D32 plane.
static unsigned fp_frontier_case, fp_frontier_tag;
static const prog_t *fp_frontier_program;
static int fp_frontier_cancel;
static uint64_t fp_frontier_canceled_scene;
static struct {
    int stamped, completed, maybe, unhanded, closed;
} fp_frontier_stat;

unsigned focused_frontier_guard(const prog_t *program, unsigned opcode) {
    return program && program == fp_frontier_program && opcode == OP_DRAW ? fp_frontier_tag : 0;
}

int focused_frontier_disposition(uint64_t scene, int recorded) {
    if (!recorded || !fp_frontier_cancel) return recorded;
    fp_frontier_cancel = 0;
    fp_frontier_canceled_scene = scene;
    return 0;
}

void focused_frontier_note(RcRegistryPosition at, int opaque, int completed, int maybe, int unhanded,
                           RcRegistryGraphicsStamp stamp) {
    if (!fp_frontier_tag || !opaque) return;
    fp_frontier_stat = (typeof(fp_frontier_stat)){.stamped = !!stamp.part, .completed = completed,
                                                .maybe = maybe, .unhanded = unhanded};
    printf("focused-placed-frontier-effect: tag=%u scene=%llu ordinal=%llu complete=%d maybe=%d unhanded=%d "
           "epoch=%llu point=%llu part=%llu\n", fp_frontier_tag, (unsigned long long)at.scene,
           (unsigned long long)at.ordinal, completed, maybe, unhanded, (unsigned long long)stamp.epoch,
           (unsigned long long)stamp.point, (unsigned long long)stamp.part);
}

void focused_frontier_settled(RcRegistryPosition at, int closed, RcRegistryResult result) {
    if (!fp_frontier_tag) return;
    fp_frontier_stat.closed = closed;
    printf("focused-placed-frontier-guard: tag=%u scene=%llu ordinal=%llu closed=%d result=%d\n", fp_frontier_tag,
           (unsigned long long)at.scene, (unsigned long long)at.ordinal, closed, result);
}

static uint64_t fp_frontier_draw(const GfxBackend *b, const FpProgram *program, const tex_t *outsider,
                                 unsigned tag, int canceled) {
    _Alignas(8) uint8_t commands[4096];
    uint8_t *end = put(commands, OP_BEGIN, NULL, 0);
    memset(&fp_frontier_stat, 0, sizeof(fp_frontier_stat));
    fp_frontier_tag = tag;
    fp_frontier_cancel = canceled;
    fp_frontier_canceled_scene = 0;
    end = fp_draw(end, program, outsider, 0);
    const uint64_t fence = xi_submit(b, commands, end);
    b->finish();
    fp_frontier_tag = 0;
    return canceled ? fp_frontier_canceled_scene : fence;
}
