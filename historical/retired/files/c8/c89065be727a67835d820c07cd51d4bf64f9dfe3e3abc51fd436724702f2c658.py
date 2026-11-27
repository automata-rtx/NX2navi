"""Add a separate actual CPU import mirror-coherency arm to the finite buffer probe."""
from hashlib import sha256
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
PARENT = HERE / "composed"
FILE = "runtime/focused_compute_probe.inc"
one = runpy.run_path(str(HERE / "compose.py"))["replace"]


def compose(source):
    anchor = "    const int finite = mode == FOCUSED_FINITE_WRITE || mode == FOCUSED_FINITE_CANCEL;"
    source = one(source, anchor, "    const int mirror = mode == 19;\n"
        "    const int finite = mirror || mode == FOCUSED_FINITE_WRITE || mode == FOCUSED_FINITE_CANCEL;")
    anchor = "    const int mapped = mode != 6;"
    source = one(source, anchor, '''    pool_t raw_input = {.magic = NVN_POOL_MAGIC, .flags = 0x22, .mem = guest + 0xc00000,
        .game_mem = guest + 0xc00000, .size = 0x100000};
    CHECK(!mirror || b->pool_init(&raw_input), "separate coherent raw source pool without report GPU writes");
''' + anchor)
    anchor = "    const uint64_t argument = (uintptr_t)window.mem + 0x40000;"
    source = one(source, anchor, "    const uint64_t argument = mirror ? (uintptr_t)raw_input.mem + 0x40000 : (uintptr_t)window.mem + 0x40000;\n"
        "    const uint64_t other_page = (uintptr_t)raw_input.mem + 0x41010;")
    anchor = '''    uint8_t *arg_report[4] = {report_pool.mem + 0x14000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x15000 + IMAGE_RMW_GUARD, report_pool.mem + 0x16000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x17000 + IMAGE_RMW_GUARD};
    const uint64_t observed = argument + 0x100;'''
    source = one(source, anchor, '''    uint8_t *arg_report[7] = {report_pool.mem + 0x14000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x15000 + IMAGE_RMW_GUARD, report_pool.mem + 0x16000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x17000 + IMAGE_RMW_GUARD, report_pool.mem + 0x18000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x19000 + IMAGE_RMW_GUARD, report_pool.mem + 0x1a000 + IMAGE_RMW_GUARD};
    const uint64_t observed = mirror ? (uintptr_t)window.mem + 0x50000 : argument + 0x100;
    if (mirror) {
        for (unsigned i = 4; i < 7; ++i) {
            const unsigned bytes = i == 6 ? 4 : 12;
            memset(arg_report[i] - IMAGE_RMW_GUARD, 0x54, bytes + 2 * IMAGE_RMW_GUARD);
            b->guest_written((uintptr_t)arg_report[i] - IMAGE_RMW_GUARD, bytes + 2 * IMAGE_RMW_GUARD);
        }
    }''')
    anchor = "    memcpy(args_copy, &groups, sizeof groups);"
    source = one(source, anchor, anchor + '''
    if (mirror) {
        const uint32_t authored[] = {FOCUSED_ARG_GUARD, 4, 3, 1, FOCUSED_ARG_GUARD};
        const uint32_t old_canary = UINT32_C(0x4eac9167);
        memcpy((void *)(uintptr_t)(argument - 4), authored, sizeof authored);
        memcpy((void *)(uintptr_t)other_page, &old_canary, sizeof old_canary);
        b->guest_written(argument - 4, sizeof authored);
        b->guest_written(other_page, sizeof old_canary);
    }
''')
    source = one(source, "{mode == FOCUSED_FINITE_WRITE ? 1 : groups.x, groups.y, groups.z}",
                         "{mode == FOCUSED_FINITE_WRITE || mirror ? 1 : groups.x, groups.y, groups.z}")
    source = one(source, "    if (finite) {\n        const p_clear_buf guards_before_arguments", "    if (finite && !mirror) {\n        const p_clear_buf guards_before_arguments")
    source = one(source, "    for (unsigned field = 0; field < 3; ++field) {", '''    if (mirror) {
        const p_clear_buf initialize_observer = {observed, 12, 0, 0};
        end = put(end, OP_CLEAR_BUF, &initialize_observer, sizeof initialize_observer);
    }
    for (unsigned field = 0; field < 3; ++field) {''')
    source = one(source, "    for (unsigned field = 0; field < 3; ++field) {", "    for (unsigned field = 0; !mirror && field < 3; ++field) {")
    anchor = "    if (finite && focused_finite_programs(&arg_writer, &arg_reader, abandon)) return 1;"
    source = one(source, anchor, anchor + '''
    if (mirror) {
        end = put(stream, OP_BEGIN, NULL, 0);
        end = focused_finite_args(end, &arg_reader, argument, observed);
        const p_copy_b2b initial = {observed, (uintptr_t)arg_report[4], 12};
        end = put(end, OP_COPY_B2B, &initial, sizeof initial);
        CHECK(xf_submit(b, stream, end), "actual uploaded initial raw import and authored mirror consumer");
        const uint32_t before[] = {4 ^ FOCUSED_ARG_XOR, 3 ^ FOCUSED_ARG_XOR, 1 ^ FOCUSED_ARG_XOR};
        if (focused_finite_report(b, arg_report[4], before, 3, "fresh full raw CPU mirror upload")) return 1;

        const uint32_t new_x = 1;
        memcpy((void *)(uintptr_t)argument, &new_x, sizeof new_x);
        b->guest_written(argument, sizeof new_x);
        end = put(stream, OP_BEGIN, NULL, 0);
        end = focused_finite_args(end, &arg_reader, argument, observed);
        const p_copy_b2b partial = {observed, (uintptr_t)arg_report[5], 12};
        const p_copy_b2b sibling = {other_page, (uintptr_t)arg_report[6], 4};
        end = put(end, OP_COPY_B2B, &partial, sizeof partial);
        end = put(end, OP_COPY_B2B, &sibling, sizeof sibling);
        CHECK(xf_submit(b, stream, end), "actual later partial host source upload completed before finite writer");
        const uint32_t updated[] = {1 ^ FOCUSED_ARG_XOR, 3 ^ FOCUSED_ARG_XOR, 1 ^ FOCUSED_ARG_XOR};
        const uint32_t canary[] = {UINT32_C(0x4eac9167)};
        if (focused_finite_report(b, arg_report[5], updated, 3, "partial CPU source bytes seen by actual GPU") ||
            focused_finite_report(b, arg_report[6], canary, 1, "adjacent page unchanged through mirror reupload")) return 1;
        printf("finite-mirror: raw=%#llx changed_bytes=4 before=4 after=1 untouched_peer=%#llx\\n",
               (unsigned long long)argument, (unsigned long long)other_page);
    }
''')
    source = one(source, 'abandon ? "cancel" : "write",', 'abandon ? "cancel" : mirror ? "mirror" : "write",')
    return one(source, "    b->pool_fini(&report_pool);", "    b->pool_fini(&report_pool);\n    if (mirror) b->pool_fini(&raw_input);")


def main():
    base = json.loads((PARENT / "fixture-source.json").read_bytes())
    output = HERE / "composed-mirror"
    for name, fingerprint in base["files"].items():
        raw = (PARENT / name).read_bytes()
        assert sha256(raw).hexdigest() == fingerprint
        if name == FILE:
            raw = compose(raw.decode()).encode()
        path = output / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(raw)
        base["files"][name] = sha256(raw).hexdigest()
    base["control"] = "actual raw imported CPU mirror initial and partial copy across completed submissions"
    (output / "fixture-source.json").write_text(json.dumps(base, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
