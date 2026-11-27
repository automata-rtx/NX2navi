"""Exercise the production descriptor-lease reducer at exact handed queue points."""

from pathlib import Path
import subprocess


HERE = Path(__file__).resolve().parent
CLANG = Path("C:/Users/Andrew/AppData/Local/Programs/2NX2Navi/toolchain/msys64/ucrt64/bin/clang.exe")


def main():
    actual = (HERE / "table-source/runtime/vk_texture_uses.h").read_text(encoding="utf-8")
    a = actual.index("static void texture_sampler_uses_release(")
    b = actual.index("static void texture_native_uses_release(", a)
    definitions = """#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
enum { TEXTURE_BATCH_SEALED = 1, TEXTURE_BATCH_HANDED, TEXTURE_BATCH_ABANDONED };
typedef struct { unsigned users; uint64_t generation; } VkSamplerSetLease;
typedef struct TextureSamplerUse {
    VkSamplerSetLease *lease;
    const void *sealed_images;
    struct TextureSamplerUse *next;
} TextureSamplerUse;
typedef struct TextureUseBatch {
    uint64_t id, fence, queue_point;
    unsigned handover;
    TextureSamplerUse *samplers;
    struct TextureUseBatch *next;
} TextureUseBatch;
static struct { TextureUseBatch *sealed_head; } texture_uses;
static int locks;
static void lock(void) { assert(!locks++); }
static void unlock(void) { assert(locks-- == 1); }
static int vk_sampler_publication_trace(void) { return 0; }
static void rt_log(const char *fmt, ...) { (void)fmt; }
"""
    assert_cases = """
int main(void) {
    VkSamplerSetLease first = {.users = 2}, later = {.users = 1}, unhanded = {.users = 2}, unknown = {.users = 1};
    TextureUseBatch batches[] = {
        {.queue_point = 1, .handover = TEXTURE_BATCH_SEALED},
        {.queue_point = 2, .handover = TEXTURE_BATCH_HANDED},
        {.queue_point = 3, .handover = TEXTURE_BATCH_ABANDONED},
        {.queue_point = 4, .handover = TEXTURE_BATCH_HANDED},
        {.queue_point = 6, .handover = TEXTURE_BATCH_HANDED},
        {.queue_point = 0, .handover = TEXTURE_BATCH_HANDED},
    };
    VkSamplerSetLease *leases[] = {&unhanded, &first, &unhanded, &first, &later, &unknown};
    for (size_t i = 0; i < 6; ++i) {
        TextureSamplerUse *use = calloc(1, sizeof *use);
        assert(use);
        use->lease = leases[i];
        batches[i].samplers = use;
        batches[i].next = i == 5 ? NULL : &batches[i + 1];
    }
    texture_uses.sealed_head = batches;
    vk_texture_sampler_prefix_complete(0);
    assert(first.users == 2 && later.users == 1 && unhanded.users == 2 && unknown.users == 1);
    vk_texture_sampler_prefix_complete(2);
    assert(first.users == 1 && later.users == 1 && unhanded.users == 2 && unknown.users == 1);
    vk_texture_sampler_prefix_complete(2);
    assert(first.users == 1);
    vk_texture_sampler_prefix_complete(5);
    assert(!first.users && later.users == 1 && unhanded.users == 2 && unknown.users == 1);
    vk_texture_sampler_prefix_complete(6);
    assert(!later.users && unhanded.users == 2 && unknown.users == 1);
    for (size_t i = 0; i < 6; ++i) texture_sampler_uses_release(&batches[i]);
    assert(!unhanded.users && !unknown.users && !locks);
}
"""
    out = HERE / "host-check"
    out.mkdir(exist_ok=True)
    c = out / "sampler_prefix.c"
    exe = out / "sampler_prefix.exe"
    c.write_text(definitions + actual[a:b] + assert_cases, encoding="utf-8")
    subprocess.run([CLANG, "-std=c11", "-Wall", "-Wextra", "-Werror", c, "-o", exe], check=True)
    subprocess.run([exe], check=True)
    print("Exact production sampler reducer passed earlier, later, abandoned and repeat disposition checks.")


if __name__ == "__main__":
    main()
