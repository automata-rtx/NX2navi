"""Extend the real mapped original OP45 witness with ordered raw result controls."""

import json
from pathlib import Path

HERE = Path(__file__).resolve().parent
BUILD = HERE.parents[1]
REFERENCE = BUILD / "resource-core-hybrid-07/focused-native/ee659198-content"
COMPUTE = "runtime/focused_compute_probe.inc"


def compose(probe, one):
    # The same original mapped VkBuffer now receives three independent native fills.
    # Both copies read the actual native allocation. Values outside these 12 bytes are checked by the
    # existing native continuation and by the separate CPU-visible report guards.
    marker = "    const uint64_t argument = (uintptr_t)window.mem + 0x40000;"
    probe = one(probe, marker, marker + """
    pool_t report_pool = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0x900000,
        .game_mem = guest + 0x900000, .size = 0x100000};
    CHECK(b->pool_init(&report_pool), "independent coherent host report import");
    uint8_t *arg_report[2] = {report_pool.mem + 0x14000 + IMAGE_RMW_GUARD,
                             report_pool.mem + 0x15000 + IMAGE_RMW_GUARD};
    for (unsigned i = 0; i < 2; ++i) {
        VkMemSpan report;
        CHECK(vk_mem_resolve((uintptr_t)arg_report[i], 12, &report) &&
              vk_mem_cpu_visible_span(&report, (uintptr_t)arg_report[i], 12),
              "actual coherent host report destination");
        memset(arg_report[i] - IMAGE_RMW_GUARD, 0x54, 12 + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)arg_report[i] - IMAGE_RMW_GUARD, 12 + 2 * IMAGE_RMW_GUARD);
    }
""")
    old = """    const p_copy_b2b args = {(uintptr_t)args_copy, argument, sizeof groups};
    end = put(end, OP_COPY_B2B, &args, sizeof args);"""
    probe = one(probe, old, """    const uint32_t arg_words[] = {groups.x, groups.y, groups.z};
    for (unsigned field = 0; field < 3; ++field) {
        const p_clear_buf init = {argument + 4 * field, 4, arg_words[field], 0};
        end = put(end, OP_CLEAR_BUF, &init, sizeof init);
    }""")
    marker = "    end = focused_playable_writer(end, &writer.program, argument);"
    probe = one(probe, marker, marker + """
    const p_copy_b2b old_args = {argument, (uintptr_t)arg_report[0], 12};
    const p_clear_buf next_args = {argument, 12, UINT32_C(0x07060504), 0};
    const p_copy_b2b new_args = {argument, (uintptr_t)arg_report[1], 12};
    end = put(end, OP_COPY_B2B, &old_args, sizeof old_args);
    end = put(end, OP_CLEAR_BUF, &next_args, sizeof next_args);
    end = put(end, OP_COPY_B2B, &new_args, sizeof new_args);
""")
    marker = '    CHECK(mode != CONTENT_OPAQUE || opaque_notes == 1, "one actual raw command had a forced opaque scope");'
    probe = one(probe, marker, marker + """
    for (unsigned i = 0; i < 2; ++i) {
        const uint8_t *cpu = arg_report[i];
        b->guest_read((uintptr_t)cpu, 12);
        for (unsigned word = 0; word < 3; ++word) {
            uint32_t got;
            memcpy(&got, cpu + 4 * word, 4);
            const uint32_t expected = abandon ? UINT32_C(0x54545454) : i ? next_args.value : arg_words[word];
            CHECK(got == expected, "actual GPU-to-guest transfer report=%u index=%u got=%#x expected=%#x",
                  i, word, got, expected);
        }
        CHECK(sparse_buffer_probe_guard(cpu - IMAGE_RMW_GUARD, IMAGE_RMW_GUARD, 0x54) &&
              sparse_buffer_probe_guard(cpu + 12, IMAGE_RMW_GUARD, 0x54), "exact report boundary guards");
    }
    printf("device-buffer: native-groups=3,3,1 successor=%#x canceled=%u cpu-report-bytes=24 guards=128 first=%#llx second=%#llx\\n",
           next_args.value, abandon, (unsigned long long)(uintptr_t)arg_report[0], (unsigned long long)(uintptr_t)arg_report[1]);
    b->pool_fini(&report_pool);
""")
    return probe


def seed(one):
    proof = json.loads((REFERENCE / "verified-probe.json").read_bytes())
    path = REFERENCE / "inputs" / COMPUTE
    from hashlib import sha256
    data = path.read_bytes()
    if sha256(data).hexdigest() != proof["source_overlay"][COMPUTE]:
        raise ValueError("Original independently verified compute fixture changed")
    return compose(data.decode("utf-8"), one)

