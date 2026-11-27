from pathlib import Path

root=Path(__file__).resolve().parent
name='vk_pipeline.c'
source=(root/'baseline/runtime'/name).read_text()
def edit(a,b):
    global source
    assert source.count(a)==1,(a,source.count(a))
    source=source.replace(a,b)

edit('#include "vk_sampler_pool_observer.h"','#include "vk_sampler_pool_observer.h"\n#include "vk_native_output.h"')
edit('    uint8_t pre;                       // compute: built and kept by the boot prebuild (lb_compute) or bg_main',
     '    uint8_t pre;                       // compute: built and kept by the boot prebuild (lb_compute) or bg_main\n'
     '    uint8_t native_output_recipe;')
edit('static __thread uint64_t mm_hash;', 'static _Thread_local VkPipeline native_output_pipe;\n'
     'static _Thread_local int native_output_compute_recipe;\n'
     'static __thread uint64_t mm_hash;')
edit('static VkShaderModule make_module(const uint32_t *w, uint64_t words, int early_ok) {',
     '''static int native_output_module_recipe(const uint32_t *words, uint64_t count) {
    static const uint8_t expected[][32] = {
        {0xfa,0x81,0x4b,0x77,0x8c,0x27,0xdf,0xc3,0x71,0xe0,0x28,0x81,0xb8,0x65,0xa3,0x8c,
         0x94,0xb5,0x05,0xb8,0xb9,0x38,0x25,0xc9,0x69,0xb0,0x45,0xfb,0xb5,0xa2,0x8a,0x73},
        {0x61,0x28,0xe8,0xa2,0x1f,0x98,0x8e,0xcd,0xf4,0x3c,0x5e,0x52,0xaf,0x6d,0x89,0xb3,
         0x50,0x99,0x1b,0x7c,0x5b,0x80,0x7b,0x43,0x29,0x8d,0xfb,0xbd,0x8d,0x11,0x72,0xd0}
    };
    // The second exact module adds only the maximal-reconvergence declaration and execution mode.
    if (count != 4402 && count != 4414) return VK_NATIVE_OUTPUT_NONE;
    uint8_t digest[32];
    rt_sha256(words, (size_t)count * sizeof *words, digest);
    return !memcmp(digest, expected[0], sizeof digest) || !memcmp(digest, expected[1], sizeof digest)
        ? VK_NATIVE_OUTPUT_P102 : VK_NATIVE_OUTPUT_NONE;
}

static VkShaderModule make_module_recipe(const uint32_t *w, uint64_t words, int early_ok, int *recipe) {''')
edit('    if (r == VK_SUCCESS && m) sampler_pool_observer_module(m, w, words);\n    free(fixed);\n    return r == VK_SUCCESS ? m : VK_NULL_HANDLE;\n}',
     '    if (r == VK_SUCCESS && m) {\n        sampler_pool_observer_module(m, w, words);\n'
     '        if (recipe) *recipe = native_output_module_recipe(w, words);\n    }\n'
     '    free(fixed);\n    return r == VK_SUCCESS ? m : VK_NULL_HANDLE;\n}\n'
     '\nstatic VkShaderModule make_module(const uint32_t *w, uint64_t words, int early_ok) {\n'
     '    return make_module_recipe(w, words, early_ok, NULL);\n}')
edit('    VkShaderModule m = make_module(code, words, 0);\n    if (!m) return free(over), VK_NULL_HANDLE;',
     '    int recipe = 0;\n    VkShaderModule m = make_module_recipe(code, words, 0, &recipe);\n'
     '    if (!m) return free(over), VK_NULL_HANDLE;')
edit('    vkDestroyShaderModule(P.device, m, NULL);\n    free(over);\n    return pipe;',
     '    native_output_pipe = pipe;\n    native_output_compute_recipe = pipe ? recipe : 0;\n'
     '    vkDestroyShaderModule(P.device, m, NULL);\n    free(over);\n    return pipe;')
edit('static VkPipeline compute_create(const GfxShader *cs, const Layout *l, int cached_only) {',
     'static VkPipeline compute_create(const GfxShader *cs, const Layout *l, int cached_only) {\n'
     '    native_output_pipe = VK_NULL_HANDLE;\n    native_output_compute_recipe = 0;')
edit('VkPipeline vk_pipeline_compute(const GfxShader *cs, const VkPipeInfo **info) {',
     'int vk_pipeline_native_output_recipe(const VkPipeInfo *info) {\n'
     '    if (!info || !info->pipeline || info->bind_point != VK_PIPELINE_BIND_POINT_COMPUTE) return 0;\n'
     '    const Pipe *pipe = (const Pipe *)((const char *)info - offsetof(Pipe, info));\n'
     '    return pipe->native_output_recipe;\n}\n\n'
     'VkPipeline vk_pipeline_compute(const GfxShader *cs, const VkPipeInfo **info) {')
edit('    p->info.pool = B ? B->pool : 0;',
     '    p->info.pool = B ? B->pool : 0;\n'
     '    if (bp == VK_PIPELINE_BIND_POINT_COMPUTE && pipeline && pipeline == native_output_pipe)\n'
     '        p->native_output_recipe = (uint8_t)native_output_compute_recipe;')
(root/'lane/runtime'/name).write_text(source,encoding='utf-8',newline='\n')
