typedef int (*PrepareFn)(TexSlot *, int, uint64_t, int, const VkCpuSampleSelection *, VkTextureSample *, VkCpuSampleRead *);
static MaterialSource provider = {{1, 4, 4, 0, 55}, 201};
static struct Instance instance = {{18}, 97};
static TextureMaterial material = {.provider = &provider, .resident = {&instance, 12}, .input = 7};

typedef struct {
    VkCpuSampleRead read;
    TexSlot bound;
    uint64_t image, view, count;
    unsigned has_view;
    int result, deferred, touched, reason, registry, released, used, disposed, slow;
} Outcome;

static void reset(void) {
    slot = (TexSlot){.t = {.d = {0, 32, 32, 1, 2, 62}, .L = {2048, 1}, .mem = (char *)1024, .serial = 53},
        .cpu_sample_mapping = 22, .cpu_sample_astc_policy = 1, .cheld = 1, .cwant = 1};
    main_entry = (Tex){.pub = {12, 55, 0}, .uploaded = 1, .material = &material};
    selected = (VkCpuSampleSelection){&main_entry, &main_entry};
    sinfo[1] = 2;
    agen[2] = 8;
    current_slot = &slot;
    touches = reason_code = reason_registry = release_count = usage = detached = slow_count = 0;
    cpu_sample_source_reads = 0;
    tex_deferred = named_table_preparing = pool_ctx = 0;
}

static void simulate(PrepareFn fn, int which, Outcome *out) {
    reset();
    *out = (Outcome){0};
    case_id = which;
    if (which == 1) main_entry.next_at = &main_entry;
    if (which == 9 || which == 11) main_entry.up_retry = 1;
    if (which == 10) main_entry.uploaded = 0;
    if (which == 12) pool_ctx = 1;
    if (which == 13) named_table_preparing = 1;
    VkTextureSample s;
    out->result = fn(&slot, 1, 101, which != 12, which == 13 ? NULL : &selected, &s, &out->read);
    out->bound = slot;
    out->image = s.image ? s.image->image : 0;
    out->view = s.view;
    out->has_view = s.has_view;
    out->count = cpu_sample_source_reads;
    out->deferred = tex_deferred;
    out->touched = touches;
    out->reason = reason_code;
    out->registry = reason_registry;
    out->released = release_count;
    out->used = usage;
    out->disposed = detached;
    out->slow = slow_count;
}

static double bench(PrepareFn fn) {
    reset();
    case_id = 0;
    volatile PrepareFn call = fn;
    volatile uint64_t mix = 0;
    VkTextureSample result;
    VkCpuSampleRead read;
    clock_t began = clock();
    for (unsigned i = 0; i < 1000000; ++i) {
        int r = call(&slot, 1, 101, 1, &selected, &result, &read);
        mix += read.instance + result.view + r;
    }
    assert(mix && cpu_sample_source_reads == 1000000 && slow_count == 0);
    return (double)(clock() - began) * 1000.0 / CLOCKS_PER_SEC;
}

int main(void) {
    for (int i = 0; i <= 13; ++i) {
        Outcome old, now;
        simulate(old_prepare, i, &old);
        simulate(cpu_sample_prepare_slot_locked, i, &now);
        // Compare all fields populated by the real preparation and publication source.
        assert(old.result == now.result && old.image == now.image && old.view == now.view && old.count == now.count &&
               old.has_view == now.has_view && old.deferred == now.deferred && old.touched == now.touched &&
               old.reason == now.reason && old.registry == now.registry && old.released == now.released &&
               old.used == now.used && old.disposed == now.disposed && old.slow == now.slow &&
               !memcmp(&old.read, &now.read, sizeof old.read) && !memcmp(&old.bound, &now.bound, sizeof old.bound));
    }
    Outcome detached_result;
    simulate(cpu_sample_prepare_slot_locked, 7, &detached_result);
    assert(detached_result.result == VK_TEXTURE_SAMPLE_READY && detached_result.disposed == 1 &&
           detached_result.view == 65 && detached_result.bound.t.serial == 153);
    for (int i = 0; i < 5; ++i) {
        double old_time, new_time;
        if (i & 1) { new_time = bench(cpu_sample_prepare_slot_locked); old_time = bench(old_prepare); }
        else { old_time = bench(old_prepare); new_time = bench(cpu_sample_prepare_slot_locked); }
        printf("retained %.3f %.3f\n", old_time, new_time);
    }
    return 0;
}
