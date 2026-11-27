import difflib
from pathlib import Path

root = Path.cwd()
stage = root / 'build/private-gpa-definite'
changed = []

def edit(name, replacements):
    path = root / name
    old = path.read_bytes().decode()
    new = old
    for src, dst in replacements:
        assert new.count(src) == 1, (name, src, new.count(src))
        new = new.replace(src, dst)
    changed.extend(difflib.unified_diff(old.splitlines(True), new.splitlines(True), 'a/' + name, 'b/' + name))
    dest = stage / 'edit' / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    dest.write_bytes(new.encode())

edit('runtime/vk.h', [
    ('} VkPipeInfo;\n', '''    // Owned compute source whose bytes exactly match the successfully created native shader module.
    // A definite-effect analysis of any other source cannot describe this pipeline.
    const GfxShader *compute_effect_shader;
} VkPipeInfo;
'''),
])
edit('runtime/vk_pipeline.c', [
    ('''static VkShaderModule make_module_status(const uint32_t *w, uint64_t words, int early_ok, VkResult *status) {
''', '''static VkShaderModule make_module_status(const uint32_t *w, uint64_t words, int early_ok, VkResult *status,
                                         int *exact_source) {
'''),
    ('''                                           : VK_ERROR_INITIALIZATION_FAILED;
    free(fixed);
''', '''                                           : VK_ERROR_INITIALIZATION_FAILED;
    if (exact_source)
        *exact_source = r == VK_SUCCESS && m && words == orig_words &&
                        (w == orig_w || memcmp(w, orig_w, ci.codeSize) == 0);
    free(fixed);
'''),
    ('return make_module_status(w, words, early_ok, NULL);', 'return make_module_status(w, words, early_ok, NULL, NULL);'),
    ('''static VkPipeline compute_create_admitted(const GfxShader *cs, const Layout *l, int cached_only, VkResult *status) {
''', '''static VkPipeline compute_create_admitted(const GfxShader *cs, const Layout *l, int cached_only,
                                          VkResult *status, int *exact_effects) {
    if (exact_effects) *exact_effects = 0;
'''),
    ('''    VkShaderModule m = make_module_status(code, words, 0, &result);''', '''    int exact_module = 0;
    VkShaderModule m = make_module_status(code, words, 0, &result,
                                          exact_effects && !over ? &exact_module : NULL);'''),
    ('''    if (status) *status = !pipe && result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    plat_crash_context(NULL);
    if (pipe) fb_note(FB_COMPUTE, &fb);''', '''    if (status) *status = !pipe && result == VK_SUCCESS ? VK_ERROR_INITIALIZATION_FAILED : result;
    if (exact_effects) *exact_effects = pipe && exact_module;
    plat_crash_context(NULL);
    if (pipe) fb_note(FB_COMPUTE, &fb);'''),
    ('''static VkPipeline compute_create(const GfxShader *cs, const Layout *l, int cached_only) {
    uint64_t words''', '''static VkPipeline compute_create(const GfxShader *cs, const Layout *l, int cached_only, int *exact_effects) {
    if (exact_effects) *exact_effects = 0;
    uint64_t words'''),
    ('compute_create_admitted(cs, l, cached_only, NULL);', 'compute_create_admitted(cs, l, cached_only, NULL, exact_effects);'),
    ('''static Pipe *compute_publish_locked(const ComputeKey *key, uint64_t hash, VkPipeline pipeline,
                                    const Layout *layout, const Bindings *bindings) {''', '''static Pipe *compute_publish_locked(const ComputeKey *key, uint64_t hash, VkPipeline pipeline,
                                    const Layout *layout, const Bindings *bindings, int exact_effects) {'''),
    ('''        return NULL;
    }
    return p;
}

VkComputePipelineResult vk_pipeline_compute_prepare''', '''        return NULL;
    }
    if (p && pipeline && exact_effects) p->info.compute_effect_shader = key->cs;
    return p;
}

VkComputePipelineResult vk_pipeline_compute_prepare'''),
    ('compute_publish_locked(&key, hash, VK_NULL_HANDLE, NULL, NULL);', 'compute_publish_locked(&key, hash, VK_NULL_HANDLE, NULL, NULL, 0);'),
    ('''    VkResult native_result;
    VkPipeline made = compute_create_admitted(cs, layout, 0, &native_result);''', '''    VkResult native_result;
    int exact_effects;
    VkPipeline made = compute_create_admitted(cs, layout, 0, &native_result, &exact_effects);'''),
    ('''    Pipe *p = compute_publish_locked(&key, hash, made, made ? layout : NULL, made ? &bindings : NULL);''', '''    Pipe *p = compute_publish_locked(&key, hash, made, made ? layout : NULL, made ? &bindings : NULL, exact_effects);'''),
    ('''        VkPipeline pipe = compute_create(cs, l, 0);
        own_cache = VK_NULL_HANDLE;''', '''        int exact_effects;
        VkPipeline pipe = compute_create(cs, l, 0, &exact_effects);
        own_cache = VK_NULL_HANDLE;'''),
    ('''            (e = compute_publish_locked(&k, h, pipe, l, &B))) {''', '''            (e = compute_publish_locked(&k, h, pipe, l, &B, exact_effects))) {'''),
    ('''    VkPipeline pipe = compute_create(cs, l, big);''', '''    int exact_effects;
    VkPipeline pipe = compute_create(cs, l, big, &exact_effects);'''),
    ('''    } else if (pipe && keep && (e = compute_publish_locked(&k, h, pipe, l, &B))) {''', '''    } else if (pipe && keep && (e = compute_publish_locked(&k, h, pipe, l, &B, exact_effects))) {'''),
    ('compute_create(sh, l, 0) : VK_NULL_HANDLE;', 'compute_create(sh, l, 0, NULL) : VK_NULL_HANDLE;'),
])
(stage/'compute-module-proof.patch').write_bytes(''.join(changed).encode())
