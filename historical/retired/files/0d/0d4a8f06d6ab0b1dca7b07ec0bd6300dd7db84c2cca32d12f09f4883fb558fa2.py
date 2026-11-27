from difflib import unified_diff
from pathlib import Path
stage = Path('build/private-native-mesh-marker')

def change(name, replacements):
    path = Path('runtime') / name
    original = path.read_bytes()
    source = original.decode().replace('\r\n', '\n')
    after = source
    for old,new,count in replacements:
        assert after.count(old) == count, (name, old[:140], after.count(old), count)
        after = after.replace(old,new)
    final = after.replace('\n','\r\n') if b'\r\n' in original else after
    (stage/'edit'/path).write_bytes(final.encode())
    return ''.join(unified_diff(original.decode().splitlines(True),final.splitlines(True),f'a/{path.as_posix()}',f'b/{path.as_posix()}'))

def add(name):
    path = 'runtime/' + name
    data = (stage/'edit'/path).read_text()
    return f'diff --git a/{path} b/{path}\nnew file mode 100644\n'+''.join(
        unified_diff([],data.splitlines(True),'/dev/null',f'b/{path}'))

header = change('vk.h', [
('''#include "resource_core_registry.h"
''','''#include "resource_core_registry.h"
#include "rc_native_rmw_word.h"
''',1),
('''                                           // layout: 1 colour, 2 depth/stencil (VK_PIPELINE_CREATE_*_FEEDBACK_LOOP_BIT_EXT)
    blend_st blend[8];''','''                                           // layout: 1 colour, 2 depth/stencil (VK_PIPELINE_CREATE_*_FEEDBACK_LOOP_BIT_EXT)
    uint8_t native_mesh_rmw_marker;        // explicit native variant for an admitted command-owned atomic marker
    blend_st blend[8];''',1),
('''enum { VK_PIPE_SUPPORT = GFX_RES_KINDS };      // VkPipeBinding.kind of the support buffer''','''enum { VK_PIPE_SUPPORT = GFX_RES_KINDS, VK_PIPE_NATIVE_MESH_RMW_MARKER };''',1),
('''    uint8_t kind;                          // GFX_RES_* or VK_PIPE_SUPPORT''','''    uint8_t kind;                          // GFX_RES_* or a VK_PIPE_* synthetic descriptor role''',1),
('''    const GfxShaderRes *res;               // the stage's reflection entry; NULL for the support buffer''','''    const GfxShaderRes *res;               // stage reflection; NULL for synthetic descriptors''',1),
('''    const GfxShader *compute_effect_shader;
} VkPipeInfo;''','''    const GfxShader *compute_effect_shader;
    // Attestation from the actual final native mesh module. A nonzero binding requires a four-byte
    // command-owned, zero-initialized STORAGE_BUFFER descriptor in set 0 for this marked variant.
    RcNativeRmwWord native_mesh_rmw;
    uint32_t native_mesh_rmw_binding;
} VkPipeInfo;''',1),
])
pipeline = change('vk_pipeline.c', [
('''                                         int *exact_source) {
    const uint32_t *orig_w''','''                                         int *exact_source, uint32_t marker_binding, RcNativeRmwWord *mesh_rmw) {
    const uint32_t *orig_w''',1),
('''    if (P.feedback >= 2) mm_hash = fnv(FNV0, w, (size_t)words * 4);
    VkShaderModuleCreateInfo ci''','''    RcNativeRmwWord rmw = {0};
    if (marker_binding) {
        size_t marked_words;
        uint32_t *marked = rc_native_rmw_word_mark(w, words, marker_binding, &rmw, &marked_words);
        if (!marked) {
            free(fixed);
            if (status) *status = VK_ERROR_FEATURE_NOT_PRESENT;
            return VK_NULL_HANDLE;
        }
        free(fixed);
        w = fixed = marked;
        words = marked_words;
    } else if (mesh_rmw) {
        rc_native_rmw_word(w, words, &rmw);
    }
    if (P.feedback >= 2) mm_hash = fnv(FNV0, w, (size_t)words * 4);
    VkShaderModuleCreateInfo ci''',1),
('''    if (exact_source)
        *exact_source = r == VK_SUCCESS''','''    if (mesh_rmw) *mesh_rmw = r == VK_SUCCESS && m ? rmw : (RcNativeRmwWord){0};
    if (exact_source)
        *exact_source = r == VK_SUCCESS''',1),
('''return make_module_status(w, words, early_ok, NULL, NULL);''','''return make_module_status(w, words, early_ok, NULL, NULL, 0, NULL);''',1),
('''// The update template of a set whose bindings are b[0..n):''','''static int native_mesh_rmw_binding_add(Bindings *b, const VkPipeState *s, uint32_t fs_off, uint32_t ts_off,
                                       uint32_t *binding) {
    // Check the ordinary layout first, so adding the sidecar cannot mask a missing reflected binding.
    if (b->n == MAX_BINDINGS || module_binding_missing(s->vs, b->b, b->n, 0) >= 0 ||
        (s->fs && module_binding_missing(s->fs, b->b, b->n, fs_off) >= 0) ||
        (s->ts && module_binding_missing(s->ts, b->b, b->n, ts_off) >= 0))
        return 0;
    uint32_t next = 1;
    for (uint32_t i = 0; i < b->n; ++i) {
        if (b->b[i].binding >= UINT16_MAX) return 0;
        if (next <= b->b[i].binding) next = b->b[i].binding + 1;
    }
    const VkDescriptorType type = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
    const VkShaderStageFlags stage = VK_SHADER_STAGE_MESH_BIT_EXT;
    b->b[b->n] = (VkDescriptorSetLayoutBinding){next, type, 1, stage, NULL};
    b->pb[b->n++] = (VkPipeBinding){(uint16_t)next, GFX_STAGE_MS, VK_PIPE_NATIVE_MESH_RMW_MARKER, type, 1, stage, NULL};
    *binding = next;
    return 1;
}

// The update template of a set whose bindings are b[0..n):''',1),
('''    uint8_t blend_en, dsb, fbl, pad;  // dsb: an enabled target blends with a SRC1 factor; fbl: VkPipeState.feedback''','''    uint8_t blend_en, dsb, fbl, native_mesh_rmw_marker;  // dsb: SRC1 factor; fbl: VkPipeState.feedback''',1),
('''    k->indep = (uint8_t)P.indep;
    k->n_color''','''    k->indep = (uint8_t)P.indep;
    k->native_mesh_rmw_marker = s->native_mesh_rmw_marker != 0;
    k->n_color''',1),
('''static VkPipeline create_graphics_admitted(const VkPipeState *s, const GKey *k, const Layout *l, uint32_t fs_off,
                                            VkResult *status)''','''static int native_mesh_writes_storage(const GfxShader *s) {
    const GfxShaderRes *storage;
    int count = gfx_shader_resources(s, GFX_RES_SSBO, &storage);
    for (int i = 0; i < count; ++i)
        if (storage[i].flags & 1) return 1;
    return 0;
}

static int native_mesh_rmw_reflected(const GfxShader *s, const RcNativeRmwWord *word) {
    if (!word->atomic_word || word->execution_model != 5365 || word->storage_set != 0 || word->c0_set != 0) return 0;
    const GfxShaderRes *resources;
    int count = gfx_shader_resources(s, GFX_RES_SSBO, &resources);
    int storage = 0;
    for (int i = 0; i < count; ++i) {
        const GfxShaderRes *r = &resources[i];
        if (r->set == word->storage_set && r->binding == word->storage_binding && r->count <= 1 && (r->flags & 1))
            storage++;
    }
    count = gfx_shader_resources(s, GFX_RES_UBO, &resources);
    int uniform = 0;
    for (int i = 0; i < count; ++i) {
        const GfxShaderRes *r = &resources[i];
        if (r->set == word->c0_set && r->binding == word->c0_binding && r->count <= 1 && r->slot == 0)
            uniform++;
    }
    return storage == 1 && uniform == 1;
}

static VkPipeline create_graphics_admitted(const VkPipeState *s, const GKey *k, const Layout *l, uint32_t fs_off,
                                            VkResult *status, uint32_t marker_binding, RcNativeRmwWord *mesh_rmw)''',1),
('''    vm = make_module(vcode, vw, 0), vm_hash = mm_hash;
    free(vpatched), free(fpatched);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (!vm || (s->fs && !fm) || (mesh && s->ts && !tm)) goto out;''','''    RcNativeRmwWord word = {0};
    VkResult module_status;
    if (mesh && (marker_binding || native_mesh_writes_storage(s->vs))) {
        vm = make_module_status(vcode, vw, 0, &module_status, NULL, marker_binding, &word);
        if (!vm) *status = module_status;
        if (!native_mesh_rmw_reflected(s->vs, &word)) word = (RcNativeRmwWord){0};
    } else {
        vm = make_module(vcode, vw, 0);
    }
    vm_hash = mm_hash;
    free(vpatched), free(fpatched);
    VkPipeline pipe = VK_NULL_HANDLE;
    if (!vm || (s->fs && !fm) || (mesh && s->ts && !tm) || (marker_binding && !word.atomic_word)) goto out;''',1),
('''    if (tm) vkDestroyShaderModule(P.device, tm, NULL);
    return pipe;
}

static VkPipeline create_graphics''','''    if (tm) vkDestroyShaderModule(P.device, tm, NULL);
    if (pipe) *mesh_rmw = word;
    return pipe;
}

static VkPipeline create_graphics''',1),
('''static VkPipeline create_graphics(const VkPipeState *s, const GKey *k, const Layout *l, uint32_t fs_off,
                                  VkResult *status) {''','''static VkPipeline create_graphics(const VkPipeState *s, const GKey *k, const Layout *l, uint32_t fs_off,
                                  VkResult *status, uint32_t marker_binding, RcNativeRmwWord *mesh_rmw) {''',1),
('''create_graphics_admitted(s, k, l, fs_off, status);''','''create_graphics_admitted(s, k, l, fs_off, status, marker_binding, mesh_rmw);''',1),
('''    r->s.prim_restart = 0;   // dynamic state: the same pipeline either way''','''    r->s.prim_restart = 0;   // dynamic state: the same pipeline either way
    r->s.native_mesh_rmw_marker = 0; // Warm records have no command-owned marker request.''',1),
('''    if (!A.on || !K.path[0]) return;
    static const uint8_t none[32];''','''    if (!A.on || !K.path[0] || s->native_mesh_rmw_marker) return;
    static const uint8_t none[32];''',1),
('''    VkResult result;
    VkPipeline pipe = create_graphics(&j->s, &j->k, j->l, j->fs_off, &result);''','''    VkResult result;
    RcNativeRmwWord word = {0};
    VkPipeline pipe = create_graphics(&j->s, &j->k, j->l, j->fs_off, &result, j->p->info.native_mesh_rmw_binding, &word);''',1),
('''    if (pipe && j->p->fast.pipeline) P.g.swaps++;
    VkPipeline retired = graphics_publish_full_locked(j->p, pipe);''','''    if (pipe && j->p->fast.pipeline) P.g.swaps++;
    if (word.atomic_word) j->p->info.native_mesh_rmw = word; // Native mesh has no fast GPL revision.
    VkPipeline retired = graphics_publish_full_locked(j->p, pipe);''',1),
('''    } else {
        if (gfx_shader_stage(s->vs) != GFX_STAGE_VS) return "stage mismatch";''','''    } else {
        if (k->native_mesh_rmw_marker) return "an atomic marker requires a native mesh shader";
        if (gfx_shader_stage(s->vs) != GFX_STAGE_VS) return "stage mismatch";''',1),
('''    uint32_t span = binding_span(s->vs);
    int mesh = is_mesh(s);''','''    uint32_t span = binding_span(s->vs);
    uint32_t marker_binding = 0;
    int mesh = is_mesh(s);''',1),
('''            (s->ts && !add_stage(&B, s->ts, span - 1 + fspan - 1))) why = "too many bindings";
        else if (!(l = layout_get_for(&B, layout_status)))''','''            (s->ts && !add_stage(&B, s->ts, span - 1 + fspan - 1))) why = "too many bindings";
        else if (k->native_mesh_rmw_marker &&
                 !native_mesh_rmw_binding_add(&B, s, span - 1, span - 1 + fspan - 1, &marker_binding))
            why = "native mesh atomic marker binding is unavailable";
        else if (!(l = layout_get_for(&B, layout_status)))''',1),
('''    p->required_layout = required;
    if (why) {''','''    p->required_layout = required;
    if (!why) p->info.native_mesh_rmw_binding = marker_binding;
    if (why) {''',1),
('''        VkResult result;
        VkPipeline pipe = create_graphics(s, k, l, span - 1, &result);''','''        VkResult result;
        RcNativeRmwWord word = {0};
        VkPipeline pipe = create_graphics(s, k, l, span - 1, &result, marker_binding, &word);''',1),
('''        (void)graphics_publish_full_locked(p, pipe);''','''        if (word.atomic_word) p->info.native_mesh_rmw = word;
        (void)graphics_publish_full_locked(p, pipe);''',1),
('''        VkPipeState s = r[i].s;
        s.vs = vs, s.fs = fs, s.ts = ts;''','''        VkPipeState s = r[i].s;
        s.native_mesh_rmw_marker = 0; // The reserved byte in older base warm records carries no request.
        s.vs = vs, s.fs = fs, s.ts = ts;''',2),
('''                                          exact_effects && !over ? &exact_module : NULL);''',
 '''                                          exact_effects && !over ? &exact_module : NULL, 0, NULL);''',1),
])
patch = header + pipeline + add('rc_native_rmw_word.h') + add('rc_native_rmw_word.c')
(stage / 'native-mesh-marker.patch').write_bytes(patch.encode())