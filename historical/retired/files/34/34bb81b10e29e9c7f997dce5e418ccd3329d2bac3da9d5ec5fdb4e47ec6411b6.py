"""Reproduce the marked fragment module for the stock draw's observed descriptor layout."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

PRIVATE = Path("D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints")
SELECTED = PRIVATE / "diagnostic-next7-field-selected-storage/diagnostic-runs/field-sync-stock-visuals/selected-storage-shaders"
REFERENCE_SHA256 = {
    "manifest.json": "f6173c667ad03a5d7d7de689affb82d64161fb6bace9e4460d8906131f7363a9",
    "fragment.spv": "165fc2376fe0b83f494afbd36af65aee82611458c9d796544a51cb1987ad6535",
    "fragment.res.json": "913bbcc6d97d67617239c4c5fbc97680ea24a74a74127d19c65beabc28430b47",
}
FRAGMENT_KEY = "86d98305a3a85dbd2b89b37e8f69893ad09ea964bf3c6ca37833fce0c86c48ab"
DRIVER = r"""
#include "rc_native_rmw_word.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    FILE *input = fopen("fragment.spv", "rb");
    assert(input && !fseek(input, 0, SEEK_END));
    const long bytes = ftell(input);
    assert(bytes > 0 && !(bytes % 4) && !fseek(input, 0, SEEK_SET));
    const size_t count = (size_t)bytes / 4;
    uint32_t *words = malloc((size_t)bytes);
    assert(words && fread(words, 4, count, input) == count && !fclose(input));
    RcNativeRmwWord raw;
    assert(rc_native_rmw_fragment(words, count, &raw));
    assert(raw.execution_model == 4 && raw.storage_set == 0 && raw.storage_binding == 2 && raw.index);

    uint32_t *selected = spirv_set(words, count, SOURCE_SET);
    assert(selected);
    FILE *candidate = fopen("fragment-selected.spv", "wb");
    assert(candidate && fwrite(selected, 4, count, candidate) == count && !fclose(candidate));

    RcNativeRmwWord proof;
    size_t marked_count;
    uint32_t *marked = rc_native_rmw_fragment_mark(selected, count, MARKER_BINDING, &proof, &marked_count);
    assert(marked && marked_count > count && proof.storage_set == SOURCE_SET &&
           proof.storage_binding == raw.storage_binding && proof.execution_model == raw.execution_model &&
           proof.atomic_word == raw.atomic_word && proof.index == raw.index);
    FILE *output = fopen("fragment-marked.spv", "wb");
    assert(output && fwrite(marked, 4, marked_count, output) == marked_count && !fclose(output));
    printf("Fragment original atomic word %zu, dynamic index %u, selected storage %u/%u, marker %u/%u\n",
        proof.atomic_word, proof.index, proof.storage_set, proof.storage_binding, proof.storage_set, MARKER_BINDING);
    free(marked);
    free(selected);
    free(words);
}
"""


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def reference():
    actual = {name: digest(SELECTED / name) for name in REFERENCE_SHA256}
    if actual != REFERENCE_SHA256:
        raise RuntimeError("The immutable matched stock fragment evidence changed")
    manifest = json.loads((SELECTED / "manifest.json").read_text(encoding="utf-8"))
    if manifest["stages"]["fragment"]["key"] != FRAGMENT_KEY or "binding selected 1/2" not in manifest["storage"]:
        raise RuntimeError("The stock fragment descriptor selection differs from the matched proof")
    return {str(SELECTED / name): checksum for name, checksum in actual.items()}


def verify_fragment_transform(frozen, compiler, out):
    reference_hashes = reference()
    runtime = frozen / "runtime"
    inputs = ("vk_pipeline.c", "rc_native_rmw_word.c", "rc_native_rmw_word.h",
              "resource_core_inventory.c", "resource_core_inventory.h", "resource_core_shader_writes.h")
    before = {name: digest(runtime / name) for name in inputs}
    pipeline = (runtime / "vk_pipeline.c").read_text(encoding="utf-8")
    # Reuse the exact set remap used by the independent graphics layout, followed by
    # the transformer compiled from the same frozen source as the linked runtime.
    remap = re.search(r"^static uint32_t \*spirv_set\([^\n]*\{\n.*?^\}", pipeline, re.M | re.S)
    if not remap or "rc_native_rmw_fragment_mark(" not in pipeline or "spirv_set(fcode, fw, 1)" not in pipeline:
        raise RuntimeError("The frozen pipeline does not contain the selected fragment marker path")
    needed = ("SPV_OP_FUNCTION", "SPV_OP_DECORATE", "SPV_DEC_DESCRIPTOR_SET")
    constants = [re.search(rf"\b{name}\s*=\s*([0-9]+)", pipeline) for name in needed]
    if not all(constants):
        raise RuntimeError("Missing production SPIR-V decoration constants")
    definitions = ", ".join(f"{name} = {value[1]}" for name, value in zip(needed, constants))

    reflected = json.loads((SELECTED / "fragment.res.json").read_text(encoding="utf-8"))
    bindings = {0} | {res["binding"] for kind in ("cbufs", "sbufs", "textures", "images")
                      for res in reflected.get(kind, []) if not res.get("pool")}
    writes = [res for res in reflected["sbufs"] if res["flags"] & 1]
    if len(writes) != 1 or writes[0]["binding"] != 2 or writes[0]["cb_offset"] * 4 != 0x510:
        raise RuntimeError("Stock fragment write reflection differs from the selected C0 binding")
    marker_binding = max(bindings) + 1
    out.mkdir()
    for name in REFERENCE_SHA256:
        shutil.copy2(SELECTED / name, out / name)
    driver = out / "fragment-transform.c"
    driver.write_text("#include <stdint.h>\n#include <stdlib.h>\n#include <string.h>\n"
                      f"enum {{ {definitions}, SOURCE_SET = 1, MARKER_BINDING = {marker_binding} }};\n"
                      + remap[0] + "\n" + DRIVER, encoding="utf-8", newline="\n")
    compiler = Path(compiler)
    validator = Path(os.environ["TEMP"]) / "navi-meshfb-capacity-20261119/tool-spirv-tools-3~1.4.363.0-1/ucrt64/bin/spirv-val.exe"
    env = dict(os.environ, PATH=os.pathsep.join([str(validator.parent), str(compiler.parent), os.environ.get("PATH", "")]))
    exe = out / "fragment-transform.exe"
    command = [compiler, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
               "-fsanitize=undefined", "-fsanitize-trap=all", "-I" + str(runtime), driver,
               runtime / "rc_native_rmw_word.c", runtime / "resource_core_inventory.c", "-o", exe]
    subprocess.run(command, check=True, cwd=out, env=env)
    report = subprocess.check_output([exe], text=True, cwd=out, env=env).strip()
    modules = ("fragment.spv", "fragment-selected.spv", "fragment-marked.spv")
    for name in modules:
        subprocess.run([validator, "--target-env", "vulkan1.3", name], check=True, cwd=out, env=env)
    assert {name: digest(runtime / name) for name in inputs} == before
    assert all(digest(out / name) == value for name, value in REFERENCE_SHA256.items())
    assert reference() == reference_hashes
    record = {"sources": before, "reference": reference_hashes, "shader_key": FRAGMENT_KEY,
              "source_set": 1, "source_binding": 2, "marker_binding": marker_binding,
              "compiler_sha256": digest(compiler), "validator_sha256": digest(validator),
              "vulkan_target": "vulkan1.3", "modules": {name: digest(out / name) for name in modules},
              "driver_sha256": digest(driver), "attestation": report}
    path = out / "fragment-transform-proof.json"
    path.write_text(json.dumps(record, indent=2) + "\n", encoding="utf-8", newline="\n")
    print(report)
    return path
