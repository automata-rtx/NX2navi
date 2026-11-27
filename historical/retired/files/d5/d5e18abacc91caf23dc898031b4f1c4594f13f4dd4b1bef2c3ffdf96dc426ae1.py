"""Extend the pinned real indirect pixel witness with finite original writable storage and readonly use."""
from hashlib import sha256
import json
from pathlib import Path
import runpy
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
BASE = HERE.parents[1] / "resource-core-hybrid-device-buffer-on-11d/focused-native/driver"
FILE = "runtime/focused_compute_probe.inc"


def replace(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"Existing indirect fixture changed: {old[:96]}")
    return source.replace(old, new, 1)


def compose(source):
    marker = "static uint8_t *focused_playable_writer("
    source = replace(source, marker, '#include "focused_finite_args.inc"\n\n' + marker)
    source = replace(source, "    const int abandon = mode == 3 || mode == CONTENT_CANCEL_CLEAR;", '''    const int finite = mode == FOCUSED_FINITE_WRITE || mode == FOCUSED_FINITE_CANCEL;
    const int abandon = mode == 3 || mode == CONTENT_CANCEL_CLEAR || mode == FOCUSED_FINITE_CANCEL;''')
    source = replace(source, '''    uint8_t *arg_report[2] = {report_pool.mem + 0x14000 + IMAGE_RMW_GUARD,
                             report_pool.mem + 0x15000 + IMAGE_RMW_GUARD};''', '''    uint8_t *arg_report[4] = {report_pool.mem + 0x14000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x15000 + IMAGE_RMW_GUARD, report_pool.mem + 0x16000 + IMAGE_RMW_GUARD,
        report_pool.mem + 0x17000 + IMAGE_RMW_GUARD};
    const uint64_t observed = argument + 0x100;
    if (finite) {
        memset(arg_report[2] - IMAGE_RMW_GUARD, 0x54, 12 + 2 * IMAGE_RMW_GUARD);
        memset(arg_report[3] - IMAGE_RMW_GUARD, 0x54, 20 + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)arg_report[2] - IMAGE_RMW_GUARD, 12 + 2 * IMAGE_RMW_GUARD);
        b->guest_written((uintptr_t)arg_report[3] - IMAGE_RMW_GUARD, 20 + 2 * IMAGE_RMW_GUARD);
    }''')
    source = replace(source, "    const uint32_t arg_words[] = {groups.x, groups.y, groups.z};",
        '''    const uint32_t arg_words[] = {mode == FOCUSED_FINITE_WRITE ? 1 : groups.x, groups.y, groups.z};
    if (finite) {
        const p_clear_buf guards_before_arguments = {argument - 4, 20, FOCUSED_ARG_GUARD, 0};
        const p_clear_buf initialize_observer = {observed, 12, UINT32_C(0x6f6f6f6f), 0};
        end = put(end, OP_CLEAR_BUF, &guards_before_arguments, sizeof guards_before_arguments);
        end = put(end, OP_CLEAR_BUF, &initialize_observer, sizeof initialize_observer);
    }''')
    source = replace(source, "    FocusedProgram reader = {0}, writer = {0};", '''    FocusedProgram reader = {0}, writer = {0}, arg_writer = {0}, arg_reader = {0};
    if (finite && focused_finite_programs(&arg_writer, &arg_reader, abandon)) return 1;''')
    marker = "    end = focused_playable_writer(end, &writer.program, argument);"
    source = replace(source, marker, '''    if (finite) {
        end = focused_finite_args(end, &arg_writer, argument, 0);
        end = focused_finite_args(end, &arg_reader, argument, observed);
        const p_copy_b2b gpu_observer = {observed, (uintptr_t)arg_report[2], 12};
        const p_copy_b2b guarded_arguments = {argument - 4, (uintptr_t)arg_report[3], 20};
        end = put(end, OP_COPY_B2B, &gpu_observer, sizeof gpu_observer);
        end = put(end, OP_COPY_B2B, &guarded_arguments, sizeof guarded_arguments);
    }
''' + marker)
    source = replace(source, " : i ? next_args.value : arg_words[word];", " : i ? next_args.value :\n"
        "                finite && word == 0 ? groups.x : arg_words[word];")
    marker = "    b->pool_fini(&report_pool);"
    source = replace(source, marker, '''    if (finite) {
        if (abandon) {
            CHECK(sparse_buffer_probe_guard(arg_report[2] - IMAGE_RMW_GUARD, 12 + 2 * IMAGE_RMW_GUARD, 0x54) &&
                  sparse_buffer_probe_guard(arg_report[3] - IMAGE_RMW_GUARD, 20 + 2 * IMAGE_RMW_GUARD, 0x54),
                  "known-unhanded observer and copy never change either report");
            end = put(stream, OP_BEGIN, NULL, 0);
            end = focused_finite_args(end, &arg_reader, argument, observed);
            const p_copy_b2b old_observer = {observed, (uintptr_t)arg_report[2], 12};
            const p_copy_b2b old_arguments = {argument - 4, (uintptr_t)arg_report[3], 20};
            end = put(end, OP_COPY_B2B, &old_observer, sizeof old_observer);
            end = put(end, OP_COPY_B2B, &old_arguments, sizeof old_arguments);
            CHECK(xf_submit(b, stream, end), "fresh handed reader of arguments after canceled writer part");
        }
        const uint32_t observed_words[] = {groups.x ^ FOCUSED_ARG_XOR, groups.y ^ FOCUSED_ARG_XOR, groups.z ^ FOCUSED_ARG_XOR};
        const uint32_t guarded_words[] = {FOCUSED_ARG_GUARD, groups.x, groups.y, groups.z, FOCUSED_ARG_GUARD};
        if (focused_finite_report(b, arg_report[2], observed_words, 3, "actual GPU readonly storage consumer") ||
            focused_finite_report(b, arg_report[3], guarded_words, 5, "bounded raw projection and GPU source guards")) return 1;
        printf("finite-buffer: mode=%s argument=%#llx writer_program=%llu readonly_program=%llu "
               "source=%u,3,1 gpu-observer=3,3,1 projection=5 guard=128\\n", abandon ? "cancel" : "write",
               (unsigned long long)argument, (unsigned long long)arg_writer.program.serial,
               (unsigned long long)arg_reader.program.serial, arg_words[0]);
    }
''' + marker)
    return source


def stage(out):
    verified = json.loads((BASE / "verified-build.json").read_bytes())
    archive_path = BASE / "probe-sources.zip"
    assert sha256(archive_path.read_bytes()).hexdigest() == verified["source_archive_sha256"]
    with ZipFile(archive_path) as archive:
        raw = archive.read(FILE)
    assert raw == (BASE / "inputs" / FILE).read_bytes()
    header, modules = runpy.run_path(str(HERE / "shaders.py"))["generate"]()
    payloads = {FILE: compose(raw.decode()).encode(),
                "runtime/focused_finite_args.inc": (HERE / "finite_args.inc").read_bytes(),
                "runtime/focused_finite_args_spv.h": header.encode()}
    for name, data in payloads.items():
        path = out / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(data)
    proof = {"fixture_base": verified["sha256"], "fixture_base_source": verified["source_archive_sha256"],
             "modules": modules, "files": {name: sha256(data).hexdigest() for name, data in payloads.items()}}
    (out / "fixture-source.json").write_text(json.dumps(proof, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    stage(HERE / "composed")
