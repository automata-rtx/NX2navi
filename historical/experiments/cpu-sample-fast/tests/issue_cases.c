typedef struct { VkCpuSampleRead read; unsigned rest[7]; } Row;
static int previous(const Row rows[4]) {
    for (unsigned i = 0; i < 4; ++i)
        if (!vk_cpu_sample_recordable_locked(&rows[i].read)) return 0;
    return 1;
}

static int compare(const Row rows[4]) {
    int want = previous(rows);
    assert(vk_cpu_sample_recordable_span_locked(rows, 4, sizeof *rows) == want);
    return want;
}

int main(void) {
    __typeof__(*instance[0].material) material = {4, {3}};
    instance[0] = (TextureMaterialInstance){{100, 13}, &material, 8};
    instance[1] = (TextureMaterialInstance){{120, 17}, &material, 9};
    batch.buckets[0] = &instance[0];
    batch.buckets[1] = &instance[1];
    const VkCpuSampleRead a = {{88, 4}, {5, 90}, 26, 100, 13, 8, 1, 3};
    const VkCpuSampleRead b = {{89, 4}, {5, 90}, 24, 120, 17, 9, 0, 3};
    assert(cpu_sample_read_matches(&a, 5, &instance[0]));
    Row rows[4] = {{.read = a}, {.read = a}, {.read = b}, {.read = b}};
    rows[1].read.view = 28;
    assert(previous(rows) && batches == 4 && images == 4 && uses == 4);
    batches = images = uses = 0;
    assert(vk_cpu_sample_recordable_span_locked(rows, 4, sizeof *rows) && batches == 1 && images == 2 && uses == 2);
    rows[1].read.upload++;
    assert(!compare(rows));
    rows[1].read = a;
    rows[1].read.version.input++;
    assert(!compare(rows));
    rows[1].read = a;
    rows[1].read.position.ordinal++;
    assert(!compare(rows));
    rows[1].read = a;
    rows[1].read.format++;
    assert(!compare(rows));
    rows[1].read = a;
    rows[1].read.view = 0;
    assert(!compare(rows));
    rows[1].read = a;
    batch_live = 0;
    assert(!compare(rows));
    batch_live = 1;
    batch.buckets[1] = NULL;
    assert(!compare(rows));
    return 0;
}
