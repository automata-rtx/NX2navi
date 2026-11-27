// Independently verify an actual alternate MapVirtual alias superseding just the first shader-produced word.
static int focused_finite_alias(const GfxBackend *b, uint8_t *guest) {
    pool_t physical = {.magic = NVN_POOL_MAGIC, .flags = 0x18c, .mem = guest + 0xa00000,
        .game_mem = guest + 0xa00000, .size = 0x100000};
    pool_t window = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (void *)(uintptr_t)RT_GPU_VA_BASE, .size = 0x100000};
    pool_t alias = {.magic = NVN_POOL_MAGIC, .flags = 0x2a1, .mem = (void *)(uintptr_t)(RT_GPU_VA_BASE + 0x200000), .size = 0x100000};
    pool_t host = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x800000,
        .game_mem = guest + 0x800000, .size = 0x100000};
    CHECK(b->pool_init(&physical) && b->pool_init(&window) && b->pool_init(&alias) && b->pool_init(&host) &&
          focused_map(&window, &physical, b) && focused_map(&alias, &physical, b), "two actual original virtual windows");
    const uint64_t source = (uintptr_t)window.mem + 0x40000;
    const uint64_t alternative = (uintptr_t)alias.mem + 0x40000;
    const uint64_t result = source + 0x100;
    VkMemSpan a, z;
    CHECK(vk_mem_resolve(source, 12, &a) && vk_mem_resolve(alternative, 4, &z) && a.alloc &&
          a.alloc == z.alloc && a.buffer == z.buffer && a.offset == z.offset && a.alloc_offset == z.alloc_offset,
          "real alias VkBuffer and allocation byte overlap");
    FocusedProgram shader = {0}, reader = {0};
    if (focused_finite_programs(&shader, &reader, 0)) return 1;
    _Alignas(8) uint8_t stream[4096];
    uint8_t *end = put(stream, OP_BEGIN, NULL, 0);
    const p_clear_buf seed[] = {{source - 4, 20, FOCUSED_ARG_GUARD, 0}, {result, 12, 0, 0},
        {source, 12, 1, 0}, {source + 4, 4, 3, 0}};
    for (unsigned i = 0; i < sizeof seed / sizeof seed[0]; ++i)
        end = put(end, OP_CLEAR_BUF, &seed[i], sizeof seed[i]);
    CHECK(xf_submit(b, stream, end), "actual handed native argument seed and raw bounds");
    uint8_t *report[] = {host.mem + 0x10000 + IMAGE_RMW_GUARD, host.mem + 0x20000 + IMAGE_RMW_GUARD,
                        host.mem + 0x30000 + IMAGE_RMW_GUARD};
    for (unsigned i = 0; i < 3; ++i) {
        const unsigned bytes = i == 2 ? 20 : 12;
        memset(report[i] - IMAGE_RMW_GUARD, 0x54, bytes + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)report[i] - IMAGE_RMW_GUARD, bytes + 2 * IMAGE_RMW_GUARD);
    }
    end = put(stream, OP_BEGIN, NULL, 0);
    end = focused_finite_args(end, &shader, source, 0);
    end = focused_finite_args(end, &reader, source, result);
    const p_copy_b2b before = {result, (uintptr_t)report[0], 12};
    end = put(end, OP_COPY_B2B, &before, sizeof before);
    const p_clear_buf replace = {alternative, 4, 2, 0};
    end = put(end, OP_CLEAR_BUF, &replace, sizeof replace);
    end = focused_finite_args(end, &reader, source, result);
    const p_copy_b2b after = {result, (uintptr_t)report[1], 12};
    const p_copy_b2b bounds = {source - 4, (uintptr_t)report[2], 20};
    end = put(end, OP_COPY_B2B, &after, sizeof after);
    end = put(end, OP_COPY_B2B, &bounds, sizeof bounds);
    CHECK(xf_submit(b, stream, end), "actual aliased successor and original reads on two cuts");
    const uint32_t old[] = {3 ^ FOCUSED_ARG_XOR, 3 ^ FOCUSED_ARG_XOR, 1 ^ FOCUSED_ARG_XOR};
    const uint32_t next[] = {2 ^ FOCUSED_ARG_XOR, 3 ^ FOCUSED_ARG_XOR, 1 ^ FOCUSED_ARG_XOR};
    const uint32_t guard[] = {FOCUSED_ARG_GUARD, 2, 3, 1, FOCUSED_ARG_GUARD};
    if (focused_finite_report(b, report[0], old, 3, "earlier frozen GPU consumer") ||
        focused_finite_report(b, report[1], next, 3, "later actual overlapping alias") ||
        focused_finite_report(b, report[2], guard, 5, "overlap changed exact bounded source word")) return 1;
    printf("finite-alias: source=%#llx alias=%#llx earlier=3 later=2 copied=44 guards=192\n",
           (unsigned long long)source, (unsigned long long)alternative);
    b->pool_fini(&host);
    b->pool_fini(&alias);
    b->pool_fini(&window);
    b->pool_fini(&physical);
    return 0;
}
