"""Verify the two pinned p102 byte streams using the renderer's exact classifier."""
import hashlib
import json
from pathlib import Path
import re
import subprocess

P = Path(__file__).resolve().parent
STAGE = P.parent
PROPOSAL = STAGE / "digest-correction/runtime/vk_pipeline.c"
SCOPE = STAGE.with_name("resource-core-hybrid-08") / "gpu-output-observer/p102-generated-c0-scope.json"
FINAL = Path("D:/NX2NaviPrivateDiagnostics/resource-path-canonical/indirect-rmw-image-producer-v1/spirv/p102-final.spv")
CLANG = (Path.home() / "AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe")


def sha(data):
    return hashlib.sha256(data).hexdigest()


def function(source, name):
    start = re.search(rf"(?m)^static [^\n]+{name}\(", source)
    assert start, name
    end = source.index("\n}", start.end()) + 2
    return source[start.start():end]


def main():
    scope = json.loads(SCOPE.read_text())
    translated = scope["cache"]["entries"]["1"]
    with Path(scope["cache"]["immutable_seed_pack"]).open("rb") as pack:
        pack.seek(translated["offset"])
        raw = pack.read(translated["bytes"])
    variant = FINAL.read_bytes()
    report = json.loads((SCOPE.parent / scope["archived_coverage_analysis"]["path"]).read_text())
    expected_archive = "6128e8a21f988ecdf43c5e52af6d89b350991b7c5b807b43298dfdbbd8d1172d"
    assert sha(raw) == translated["sha256"] and sha(variant) == expected_archive
    assert expected_archive in json.dumps(report)
    raw_path = P / "p102-seed.spv"
    raw_path.write_bytes(raw)
    source = PROPOSAL.read_text()
    names = ("spirv_fixup", "uses_subgroup_ops", "spirv_reconverge", "spirv_pool_rebind", "fog_skip_block",
             "spirv_fog_keep_froxels", "native_output_module_recipe")
    prefix = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>
#include <bcrypt.h>
enum { SPV_OP_ENTRY_POINT = 15, SPV_OP_TYPE_POINTER = 32, SPV_OP_CONSTANT = 43,
       SPV_OP_FUNCTION = 54, SPV_OP_VARIABLE = 59, SPV_OP_DECORATE = 71, SPV_DEC_BUILTIN = 11,
       SPV_DEC_BINDING = 33, SPV_DEC_DESCRIPTOR_SET = 34 };
enum { VK_POOL_TEX = 32768, VK_POOL_SAMP = 4096, VK_POOL_KINDS = 16 };
enum { VK_NATIVE_OUTPUT_NONE, VK_NATIVE_OUTPUT_P102 };
typedef struct { struct { struct { uint32_t maxCombinedClipAndCullDistances; } limits; } props; } VkCtx;
static VkCtx *vk_ctx(void) { return NULL; }
static unsigned vk_pool_kinds_used;
static const char *cfg_get(const char *name) { (void)name; return NULL; }
#define LOG_ONCE(...) ((void)0)
static void rt_sha256(const void *data, size_t size, uint8_t out[32]) {
    BCRYPT_ALG_HANDLE algo;
    assert(BCryptOpenAlgorithmProvider(&algo, BCRYPT_SHA256_ALGORITHM, NULL, 0) == 0);
    assert(BCryptHash(algo, NULL, 0, (PUCHAR)data, (ULONG)size, out, 32) == 0);
    assert(BCryptCloseAlgorithmProvider(algo, 0) == 0);
}
'''
    test = r'''
static uint32_t *read_words(const char *path, uint64_t *count) {
    FILE *f = fopen(path, "rb");
    assert(f && fseek(f, 0, SEEK_END) == 0);
    long length = ftell(f);
    assert(length > 20 && length % 4 == 0 && fseek(f, 0, SEEK_SET) == 0);
    uint32_t *words = malloc((size_t)length);
    assert(words && fread(words, 1, (size_t)length, f) == (size_t)length);
    fclose(f);
    *count = (uint64_t)length / 4;
    return words;
}
int main(int argc, char **argv) {
    assert(argc == 3);
    uint64_t raw_n, final_n, transformed_n = 0;
    uint32_t *raw = read_words(argv[1], &raw_n), *final = read_words(argv[2], &final_n);
    assert(native_output_module_recipe(raw, raw_n) == VK_NATIVE_OUTPUT_P102);
    assert(native_output_module_recipe(final, final_n) == VK_NATIVE_OUTPUT_P102);
    assert(!spirv_fog_keep_froxels(raw, raw_n));
    assert(!spirv_fixup(raw, raw_n, &transformed_n));
    assert(!spirv_pool_rebind(raw, raw_n));
    uint32_t *transformed = spirv_reconverge(raw, raw_n, &transformed_n);
    assert(transformed && transformed_n == final_n);
    assert(!memcmp(transformed, final, final_n * sizeof *final));
    assert(native_output_module_recipe(transformed, transformed_n) == VK_NATIVE_OUTPUT_P102);
    raw[raw_n - 3] ^= 1;
    final[final_n - 3] ^= 1;
    assert(native_output_module_recipe(raw, raw_n) == VK_NATIVE_OUTPUT_NONE);
    assert(native_output_module_recipe(final, final_n) == VK_NATIVE_OUTPUT_NONE);
    assert(native_output_module_recipe(transformed, transformed_n - 1) == VK_NATIVE_OUTPUT_NONE);
    free(transformed);
    free(final);
    free(raw);
    puts("Exact translated+reconverged bytes, runtime transformation and one-word mutations verified");
    return 0;
}
'''
    c_path = P / "archived-p102-classifier.c"
    exe = P / "archived-p102-classifier.exe"
    c_path.write_text(prefix + "\n\n".join(function(source, name) for name in names) + test)
    subprocess.run([CLANG, "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined", "-fsanitize-trap=undefined",
                    c_path, "-lbcrypt", "-o", exe], check=True)
    result = subprocess.run([exe, raw_path, FINAL], capture_output=True, text=True, check=True)
    (P / "archived-p102-classifier.json").write_text(json.dumps({
        "proposal_source_sha256": sha(PROPOSAL.read_bytes()),
        "translated_sha256": sha(raw), "translated_words": len(raw) // 4,
        "reconverged_sha256": sha(variant), "reconverged_words": len(variant) // 4,
        "tested_functions": names, "result": result.stdout.strip()
    }, indent=2) + "\n")
    print(result.stdout.strip())


if __name__ == "__main__":
    main()
