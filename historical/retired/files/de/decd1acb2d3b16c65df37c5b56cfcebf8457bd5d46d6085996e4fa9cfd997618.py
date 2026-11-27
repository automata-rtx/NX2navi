"""Prepare the save-free resolved native index and pointer binding witness."""
from hashlib import sha256
from pathlib import Path
from runpy import run_path
from zipfile import ZIP_DEFLATED, ZipFile
import argparse

HERE = Path(__file__).resolve().parent
COMPOSE = run_path(str(HERE / "compose.py"), run_name="resolved_probe_source")
PARENT = COMPOSE["PARENT"]
STAGE10 = HERE.parent / "resource-core-hybrid-10c/focused-native"
RECIPE = COMPOSE["RECIPE"]
SOURCE = COMPOSE["SOURCE"]
UNITS = (*COMPOSE["UNITS"], "vk_exec.c", "vk_exec_probe.c")

def edit(source, old, new):
    assert source.count(old) == 1, old
    return source.replace(old, new, 1)


def focused_probe():
    probe = (STAGE10 / "probe.inc").read_text(encoding="utf8")
    probe = edit(probe, r'{\"binding\":2,\"cb_slot\":0,\"cb_offset\":324,\"flags\":0}',
        r'{\"binding\":2,\"cb_slot\":4,\"cb_offset\":2,\"flags\":0}')
    probe = edit(probe, "    uint64_t uniform, indices;",
        "    uint64_t uniform, indices, second_indices, selector;\n    uint32_t left_color;")
    probe = edit(probe, "    next = put(next, OP_BIND_SSBO, &storage, sizeof storage);",
        """    next = put(next, OP_BIND_SSBO, &storage, sizeof storage);
    const p_bind_buf selector = {NVN_STAGE_FS, 1, test->selector, 16};
    next = put(next, OP_BIND_UBO, &selector, sizeof selector);""")
    probe = edit(probe, "    next = put(next, OP_DRAW_IDX, &draw, sizeof draw);",
        """    next = put(next, OP_DRAW_IDX, &draw, sizeof draw);
    if (test->second_indices) {
        p_draw_idx second = draw;
        second.itype = NVN_INDEX_TYPE_UNSIGNED_INT;
        second.ibuf = test->second_indices;
        next = put(next, OP_DRAW_IDX, &second, sizeof second);
    }""")
    probe = edit(probe,
        "                ((x >= REG_W / 2) == test->right ? test->color : REG_BLACK);",
        "                (x >= REG_W / 2 ? test->color : test->left_color);")
    probe = edit(probe, '#include "focused_regular_mirror.inc"',
        (HERE / "focused_resolved.inc").read_text(encoding="utf8"))
    probe = edit(probe, '    const int direct = !strcmp(mode, "direct");\n    reg_probe.mirror = !strcmp(mode, "mirror");',
        "    (void)mode;\n    reg_probe.mirror = 1;")
    start = probe.index("    if (reg_probe.mirror) {\n        test.program")
    return probe[:start] + "    test.program = &programs[2].program;\n    return focused_resolved_packet(b, &test, raw);\n}\n"


def stage(output, syntax):
    proof, manifest, inherited, delta = COMPOSE["stage"]()
    recipe = run_path(str(RECIPE), run_name="resolved_probe_link")
    check = recipe["check_hash"]
    for name in ("ocarina.exe", "link.rsp"):
        check(PARENT / name, proof["sha256"] if name == "ocarina.exe" else manifest["link_response_sha256"])
    ordered = recipe["read_response"](PARENT / "link.rsp")
    selected = {**manifest["baseline_link_inputs"], **manifest["recompiled_objects"]}
    recipe["check_hashes"]({str(path): selected[str(path)] for path in ordered})
    recipe["check_hashes"](manifest["generated_or_external_inputs"])
    fixture = {**inherited, **delta}

    def get(name):
        path = "runtime/" + name
        if path in fixture:
            return fixture[path].decode().replace("\r\n", "\n")
        source = SOURCE / path
        check(source, manifest["effective_source_inputs"][path])
        return source.read_text(encoding="utf8")

    def put(name, text):
        fixture["runtime/" + name] = text.encode()

    probe = edit(get("vk_exec_probe.c"), "int probe_vkexec(void) {",
        '#include "focused_resolved_probe.inc"\n\nint probe_vkexec(void) {')
    probe = edit(probe, "    uint64_t first = 0, last = 0;", """    const char *focused = getenv("NX2NAVI_PROBE_RESOLVED_BUFFER");
    if (focused) {
        const int bad = focused_regular_probe(b, guest, focused);
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;""")
    put("vk_exec_probe.c", probe)
    put("focused_resolved_probe.inc", focused_probe())
    put("vk_exec.c", edit(get("vk_exec.c"), "    return ex->recorded - part_start;   // what the last part holds",
        "    extern int focused_regular_finish_recording(int);\n"
        "    return focused_regular_finish_recording(ex->recorded - part_start);"))
    marker = "    uint32_t ncbi = part_list(cbi, pro, s->cb, recorded);"
    put("vk_sync.c", edit(get("vk_sync.c"), marker, marker + """
    extern void focused_regular_queue_part(uint64_t, int);
    int focused_body = 0;
    for (uint32_t i = 0; i < ncbi; ++i) focused_body |= cbi[i].commandBuffer == s->cb;
    focused_regular_queue_part(fence, focused_body);"""))
    draw = get("vk_exec_draw.c")
    anchor = """    if (retain)
        effect->buffer_pointers[effect->buffer_pointer_count++] = (BufferPointerMemo){.key = {stage, res}, .read = read};"""
    draw = edit(draw, anchor, anchor + """
    if (retain) {
        extern void focused_resolved_pointer_observed(uint64_t, uint64_t, uint64_t);
        focused_resolved_pointer_observed(read.address, read.offset, read.value);
    }""")
    anchor = "                if (effect_current) effect_current->reused_buffer_sets |= (uint8_t)(1u << s);"
    assert draw.count(anchor) == 2
    draw = draw.replace(anchor, anchor + """
                if (s == 1) {
                    extern void focused_resolved_equal_packet(uint64_t, uint64_t);
                    focused_resolved_equal_packet(ex->fence, vk_regular_buffer_current_part(ex->fence));
                }""")
    put("vk_exec_draw.c", draw)
    output.mkdir(parents=True, exist_ok=True)
    module = output / "focused_regular_spv.h"
    shaders = run_path(str(STAGE10 / "make_regular_probe.py"), run_name="resolved_probe_shader")["generate"](module)
    fixture["runtime/focused_regular_spv.h"] = module.read_bytes()
    roots = []
    for name, raw in sorted(fixture.items()):
        path = output / "inputs" / name
        recipe["materialize"](path, raw)
        roots.append({"type": "file", "name": (SOURCE / name).as_posix(), "external-contents": path.as_posix()})
    mapping = output / "overlay.json"
    recipe["write_json"](mapping, {"version": 0, "use-external-names": False, "case-sensitive": False, "roots": roots})
    hybrid = recipe["read_json"](recipe["HYBRID"] / "input-manifest.json")
    recipe["stage_compile_templates"](hybrid, list(UNITS), ordered)
    for name in UNITS:
        obj, = (path for path in ordered if path.name == "rt_" + Path(name).stem + ".o")
        command = hybrid["compile"][name]
        command[command.index("-o") + 1] = str(obj)
    recipe["compile_units"].__globals__["OUT"] = output
    env = recipe["link_environment"](hybrid)
    commands, replaces = recipe["compile_units"](hybrid, list(UNITS), mapping, ordered, env, syntax)
    receipt = {"parent": proof["sha256"], "sources": {name: sha256(raw).hexdigest() for name, raw in sorted(delta.items())},
               "shader": shaders, "syntax": commands}
    if not syntax:
        recipe["check_hashes"](manifest["additional_link_inputs"])
        link = [arg for arg in manifest["link"] if arg not in ("-Wl,--trace", "-Wl,--no-insert-timestamp")]
        exe, command, _, rsp, linked = recipe["link_candidate"]({**manifest, "link": link}, ordered, replaces, env)
        assert linked == manifest["additional_link_inputs"]
        path = output / "ocarina.exe"
        exe.rename(path)
        archive = output / "probe-sources.zip"
        with ZipFile(archive, "w", compression=ZIP_DEFLATED, compresslevel=5) as proof_zip:
            for name, raw in sorted(fixture.items()):
                proof_zip.writestr(name, raw)
            for name in ("compose.py", "stage_fixture.py", "focused_resolved.inc", "vk_resolved_pointer_draw.inc"):
                proof_zip.write(HERE / name, "probe/" + name)
        receipt.update({"sha256": recipe["file_hash"](path), "archive_sha256": recipe["file_hash"](archive),
                        "link": command, "rsp_sha256": recipe["file_hash"](rsp)})
    recipe["write_json"](output / ("source-check.json" if syntax else "verified-build.json"), receipt)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--link", action="store_true")
    args = parser.parse_args()
    stage(HERE / ("focused-native-v2" if args.link else "focused-syntax"), not args.link)

