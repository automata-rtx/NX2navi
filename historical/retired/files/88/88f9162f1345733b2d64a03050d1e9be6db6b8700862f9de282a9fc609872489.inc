static uint64_t focused_selector_addr, focused_selector_next;
static unsigned focused_selector_armed, focused_selector_changed, focused_equal_packets;

void focused_resolved_pointer_observed(uint64_t address, uint64_t offset, uint64_t value) {
    if (!focused_selector_armed || address + offset != focused_selector_addr) return;
    focused_selector_armed = 0;
    focused_selector_changed++;
    memcpy((void *)(uintptr_t)focused_selector_addr, &focused_selector_next, sizeof focused_selector_next);
    reg_probe.backend->guest_written(focused_selector_addr, sizeof focused_selector_next);
    printf("resolved-fixture: selector mutation address=%#llx before=%#llx after=%#llx\n",
        (unsigned long long)focused_selector_addr, (unsigned long long)value, (unsigned long long)focused_selector_next);
}

void focused_resolved_equal_packet(uint64_t scene, uint64_t part) {
    if (!reg_probe.backend) return;
    focused_equal_packets++;
    printf("resolved-fixture: equal-set scene=%llu part=%llu\n",
        (unsigned long long)scene, (unsigned long long)part);
}

static int focused_resolved_packet(const GfxBackend *b, FocusedRegularDraw *test, uint8_t *raw) {
    const float vertices[][4] = {
        {-1,-1,0,1}, {0,-1,0,1}, {-1,1,0,1}, {-1,1,0,1}, {0,-1,0,1}, {0,1,0,1},
        {0,-1,0,1}, {1,-1,0,1}, {0,1,0,1}, {0,1,0,1}, {1,-1,0,1}, {1,1,0,1},
    };
    memcpy(raw + REG_SOURCE_VERTEX, vertices, sizeof vertices);
    const uint64_t first = (uintptr_t)(raw + REG_SOURCE_FS);
    const uint64_t second = (uintptr_t)(raw + REG_SOURCE_FS + 0x800);
    const uint32_t red_only[] = {0, 0, 0, 0};
    memcpy((void *)(uintptr_t)second, red_only, sizeof red_only);
    focused_selector_addr = (uintptr_t)(raw + 0x71008);
    focused_selector_next = second;
    memcpy((void *)(uintptr_t)focused_selector_addr, &first, sizeof first);
    b->guest_written((uintptr_t)raw, 0x80000);

    test->itype = NVN_INDEX_TYPE_UNSIGNED_SHORT;
    test->indices = (uintptr_t)(raw + REG_SOURCE_INDEX + 0x1000);
    test->count = 6;
    test->second_indices = (uintptr_t)(raw + REG_SOURCE_INDEX + 0x2000);
    test->selector = focused_selector_addr - 8;
    test->phase = "same-set-native-u16-u32";
    test->right = 1;
    test->left_color = test->color = REG_MAGENTA;
    if (regular_draw(b, test)) return 1;
    CHECK(focused_equal_packets > 0, "actual equal graphics descriptor state reused");

    test->phase = "original-pointer-cut-u16-u32";
    focused_selector_armed = 1;
    test->left_color = UINT32_C(0xff0000ff);
    if (regular_draw(b, test)) return 1;
    CHECK(!focused_selector_armed && focused_selector_changed == 1, "original selector changes once between memo and resolve");

    test->phase = "known-unhanded-native-input";
    test->cancel = 1;
    if (regular_draw(b, test)) return 1;
    printf("resolved-fixture: passed pixels=%u guards=%u equal_sets=%u original_selector_changes=%u\n",
        3 * REG_W * REG_H, 3 * (2 * REG_GUARD + REG_H * (REG_PITCH - REG_W * 4)), focused_equal_packets, focused_selector_changed);
    return 0;
}

