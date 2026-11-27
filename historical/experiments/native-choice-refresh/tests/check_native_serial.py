"""Exercise the WIP16 and candidate native address proofs against the same resolver."""

import ctypes
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from textwrap import dedent


HERE = Path(__file__).resolve().parent
CANDIDATE = HERE.parent / "source/runtime"
sys.path.insert(0, str(HERE.parents[1] / "address-index/tests"))
from check_selection import BASELINE, CANDIDATE as PREVIOUS, CUSTODY, MANIFEST, REPLAY, definition, generated


def extract(parts):
    return "\n".join(definition(path.read_text(encoding="utf-8"), name) for path, name in parts)


def main():
    out = HERE / "compiled"
    out.mkdir(exist_ok=True)
    runtime = BASELINE / "vk_texture.c"
    resolver = [
        "make_key", "same_but_swizzle", "follow_size_matches", "follow_size_ok", "mirror_refused",
        "tex_mirrored", "from_storage", "alias_has_gpu_content", "stale_kept", "slot_storage_readable",
        "slot_result_view", "native_texture_mapping_matches",
    ]
    generated(out / "original_resolver.h", "static uint64_t n_follow_refused;\n" + extract(
        [(runtime, name) for name in resolver]
        + [(BASELINE / "native_sample_origin.inc", "slot_resident_choice"), (runtime, "slot_resolve")]
    ))
    types = (CANDIDATE / "vk_texture_table.h").read_text(encoding="utf-8")
    batch = re.search(r"typedef struct \{[^{}]+\} VkTextureTableAddressBatch;", types)
    reasons = re.search(r"enum \{\s*VK_TABLE_NATIVE_ACCEPTED[^{}]+\};", types)
    assert batch and reasons
    generated(out / "candidate_batch.h", batch.group() + "\n" + reasons.group())
    custody = CUSTODY / "vk_native_custody_memory.inc"
    generated(out / "candidate_custody.h", extract([
        (custody, name) for name in ("native_image_link", "native_image_lock", "vk_native_image_hold_matches",
                                      "vk_native_image_hold_retired", "vk_native_image_hold_current")
    ]))
    generated(out / "original_touch.h", extract([(runtime, "touch")]))
    sample = CANDIDATE / "texture_table_sample.inc"
    proof = "vk_texture_table_selection_unchanged_locked"
    old_proof = extract([(PREVIOUS / sample.name, proof)]).replace(proof, "previous_native_proof", 1)
    stubs = dedent("""
        static int turn_due, refuse_effect;
        static uint64_t effect_checks;
        static int vk_exec_turn_due(void) { return turn_due; }
        static int vk_exec_effects_read_allowed(uint64_t addr, uint64_t size) {
            assert(addr && size);
            ++effect_checks;
            return !refuse_effect;
        }
    """)
    generated(out / "candidate_selection.h", stubs + extract([
        (sample, name) for name in ("named_table_touch_native", "named_table_same_native_choice",
                                    "named_table_native_refused", "named_table_refresh_native_serial", proof)
    ]) + "\n" + old_proof)
    callback_stubs = dedent("""
        static uint64_t named_table_serial_refreshed;
        static uint64_t named_table_native_attempts, named_table_native_outcomes[VK_TABLE_NATIVE_RESULTS];
        static uint32_t named_table_serial_rows;
        static uint16_t named_table_serial_cells[VK_POOL_TEX];
    """)
    generated(out / "candidate_callback.h", callback_stubs + extract([
        (CANDIDATE / "texture_table_draw.inc", "named_table_address_affected")
    ]))
    generated(out / "candidate_watch.h", extract([(PREVIOUS / "texture_table_watch.h", "texture_table_watch_address")]))
    generated(out / "audit_records.h", "static const AuditRecord audit_records[] = {};\n")

    retained_fixture = (PREVIOUS.parent.parent / "tests/check_selection.c").read_text(encoding="utf-8")
    replacements = [
        ("checked_authority, use_round, use_frame, samp_frame;", "checked_authority, use_round, use_frame, samp_frame, wr_fence;"),
        ("typedef struct { uint64_t serial; uint8_t kind; } VkTableSelection;",
         "typedef struct { uint64_t serial; const Tex *resident; uint8_t kind; } VkTableSelection;"),
        ("before.selection, before.resolved, before.image, before.holder, NULL);",
         "before.selection, before.resolved, before.image, before.holder, NULL, NULL, NULL);"),
        ("int main(void) {", '#include "native_serial_cases.inc"\n\nint main(void) {\n    native_serial_checks();'),
    ]
    for old, new in replacements:
        assert retained_fixture.count(old) == 1, old
        retained_fixture = retained_fixture.replace(old, new)
    generated(out / "fixture.c", retained_fixture)
    exe = out / "named-native-serial.exe"
    clang = Path(json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"]}
    if os.name == "nt":
        ctypes.windll.kernel32.SetErrorMode(0x8003)
    subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    "-fsanitize=undefined", "-fsanitize-trap=all", "-DBASELINE_ONLY=0", "-I", str(out),
                    "-I", str(HERE), "-I", str(PREVIOUS), "-I", str(REPLAY), str(out / "fixture.c"),
                    str(PREVIOUS / "fresh_deps.c"), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
