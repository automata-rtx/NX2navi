"""Check actual physical baseline capture and native alias rollback under Clang UBSan."""
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


TESTS = Path(__file__).resolve().parent


def definition(memory, name):
    match = re.search(r"^(?:static )?[A-Za-z_][\w \t*]*\b" + name + r"\([^;{}]*\)\s*\{", memory, re.M)
    if not match:
        raise ValueError(f"Missing definition for {name}")
    depth = 1
    end = match.end()
    while depth:
        depth += (memory[end] == "{") - (memory[end] == "}")
        end += 1
    return memory[match.start():end]


def main(root=TESTS.parent, memory_path=None):
    runtime = root / "runtime"
    compiler = os.environ.get("CC") or shutil.which("clang")
    if not compiler:
        raise SystemExit("Clang is required (set CC)")
    cc = Path(shutil.which(compiler) or compiler).resolve()
    include = Path(os.environ.get("VMA_INCLUDE", cc.parent.parent / "include/vma"))
    memory = (memory_path or runtime / "vk_memory.c").read_text(encoding="utf-8")
    start = memory.index("#define IMAGE_ALIAS_BASELINE_LIMIT ")
    end = memory.index("VkMemImageAliasPlacement vk_mem_bind_image_alias(", start)
    host = (runtime / "resource_host_write.c").read_text(encoding="utf-8")
    origin = "\n".join((definition(host, "resource_host_interval_slice"), definition(memory, "physical_initial_fill_covers"),
                        definition(memory, "physical_origin_initialize"),
                        definition(memory, "pool_device_span"),
                        definition(memory, "pool_image_alias_provider_locked"), memory[start:end],
                        definition(memory, "device_intervals"), definition(memory, "vk_mem_device_intervals"),
                        definition(memory, "vk_mem_device_writer_intervals"), definition(memory, "vk_mem_span_input_intervals")))
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="native-image-baseline-") as temporary:
        directory = Path(temporary)
        (directory / "origin_extract.h").write_text(origin, encoding="utf-8")
        (directory / "origin_bind_extract.h").write_text(definition(memory, "vk_mem_bind_image_alias"), encoding="utf-8")
        exe = directory / ("check.exe" if os.name == "nt" else "check")
        subprocess.run([str(cc), "-std=c11", "-O1", "-fsanitize=undefined", "-fsanitize-trap=undefined",
                        f"-I{include}", f"-I{directory}", f"-I{root / 'tests'}", f"-I{runtime}",
                        "-DRC_REGISTRY_SINGLE_THREADED=1", "-DRC_BACKING_SINGLE_THREADED=1",
                        str(TESTS / "native_image_baseline_fixture.c"),
                        str(runtime / "resource_core_registry.c"), str(runtime / "resource_core_backing.c"),
                        "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True)


if __name__ == "__main__":
    main()
