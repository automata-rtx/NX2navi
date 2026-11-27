"""Test address producer transitions and the resident resolver without a game or Vulkan."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys


HERE = Path(__file__).resolve().parent
MATCH = HERE.parents[1]
sys.path.insert(0, str(MATCH / "texture-reuse/tests"))
from check_selection import BASELINE, MANIFEST, definition, generated


def main():
    out = HERE / "producer-compiled"
    out.mkdir(exist_ok=True)
    baseline = (BASELINE / "vk_texture.c").read_text(encoding="utf-8")
    resolver = (BASELINE / "native_sample_origin.inc").read_text(encoding="utf-8")
    source = (HERE.parent / "source/runtime/vk_texture.c").read_text(encoding="utf-8")
    names = ("make_key", "same_but_swizzle", "follow_size_matches", "follow_size_ok", "mirror_refused",
             "tex_mirrored", "from_storage", "alias_has_gpu_content", "stale_kept", "slot_storage_readable",
             "slot_result_view")
    generated(out / "original_resolver.h", "static uint64_t n_follow_refused;\n" +
              "\n".join(definition(baseline, name) for name in names) + definition(resolver, "slot_resident_choice") +
              definition(baseline, "slot_resolve"))
    generated(out / "audit_records.h", "static const AuditRecord audit_records[] = {};")

    ownership = definition(source, "gpu_written_prepared")
    assert ownership.index("resource_image_written(") < ownership.index("pool_gpu_owned(e);")
    direct_transition = re.search(r"pool_gpu_owned\(e\);(.*?)e->pub\.gpu_owned = 1;", ownership, re.S).group(1)
    functions = ("agen_idx", "dirty_push", "gs_at", "tex_gen_bump_legacy", "tex_gen_bump", "vk_texture_release")
    generated(out / "candidate_producers.h", "\n".join(definition(source, name) for name in functions) +
              "static void gpu_ownership_transition(Tex *e) {" + direct_transition + "e->pub.gpu_owned = 1;\n}")
    clang = Path(os.environ.get("CC") or json.loads(MANIFEST.read_bytes())["compile"]["vk_exec.c"][0])
    env = {**os.environ, "PATH": str(clang.parent) + os.pathsep + os.environ["PATH"]}
    exe = out / "check_source_producers.exe"
    subprocess.run([str(clang), "-std=gnu11", "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    "-fsanitize=undefined", "-fsanitize-trap=all", "-I", str(out),
                    str(HERE / "check_source_producers.c"), "-o", str(exe)], env=env, check=True)
    subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
