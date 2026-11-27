#include "finite_handle_eval.h"
#include "vk_finite_handle_source.inc"

enum { FH_SHADOW_RATE = 128, FH_SHADOW_LIMIT = 8192, FH_SHADOW_STAGES = 3 };
typedef enum {
    FH_SHADOW_RESOLVED, FH_SHADOW_PLAN_FAILED, FH_SHADOW_NO_NAMED_CUT, FH_SHADOW_SCOPE,
    FH_SHADOW_LAYOUT, FH_SHADOW_INVENTORY, FH_SHADOW_SHADER_ID, FH_SHADOW_NO_RECIPE,
    FH_SHADOW_UNRESOLVED, FH_SHADOW_EFFECT_SHADER, FH_SHADOW_SOURCE_BEGIN,
    FH_SHADOW_SOURCE_MISSING, FH_SHADOW_BINDING_MISSING, FH_SHADOW_SOURCE_OUTSIDE,
    FH_SHADOW_SOURCE_UNORDERED, FH_SHADOW_SOURCE_LEASE, FH_SHADOW_SOURCE_NON_HOST,
    FH_SHADOW_SOURCE_NOT_FROZEN, FH_SHADOW_SOURCE_CHANGED, FH_SHADOW_EVALUATOR,
    FH_SHADOW_OUTCOMES,
} FhShadowOutcome;

typedef struct {
    uint8_t input_id[32], cache_key[32], translated_hash[32];
    uint8_t stage, has_identity, pooled;
} FhShadowStage;
typedef struct {
    uint64_t frame, scene, ordinal, program, plan_ns, shadow_ns;
    int64_t world_us;
    unsigned plan_calls, named_calls, handles, stage_count, outcome, failure_stage;
    FhShadowStage stage[FH_SHADOW_STAGES];
} FhShadowRow;
typedef struct {
    VkCommandBuffer command;
    VkPipeline pipeline;
    const prog_t *program;
    RcRegistryPosition position;
    FhShadowRow row;
} FhShadowSample;

static struct {
    int state, closed;
    const char *path;
    FhShadowRow *rows;
    unsigned attempted;
    uint8_t ready[FH_SHADOW_LIMIT];
} finite_shadow;

static int finite_shadow_enabled(void) {
    int state = __atomic_load_n(&finite_shadow.state, __ATOMIC_ACQUIRE);
    if (state) return state == 2;
    if (!__atomic_compare_exchange_n(&finite_shadow.state, &state, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return state == 2;
    const char *path = cfg_get("NX2NAVI_FINITE_HANDLES_SHADOW");
    FhShadowRow *rows = path && *path ? calloc(FH_SHADOW_LIMIT, sizeof *rows) : NULL;
    if (path && *path && !rows) rt_log("finite handle shadow: recorder allocation failed");
    finite_shadow.path = path;
    finite_shadow.rows = rows;
    __atomic_store_n(&finite_shadow.state, rows ? 2 : -1, __ATOMIC_RELEASE);
    return rows != NULL;
}

static int finite_shadow_pick(VkExec *ex, const VkPipeInfo *info, FhShadowSample *sample) {
    if (!finite_shadow_enabled() || __atomic_load_n(&finite_shadow.closed, __ATOMIC_RELAXED)) return 0;
    const int64_t world = frame_step_world_us();
    if (world < 0) return 0;
    static _Thread_local uint64_t random;
    if (!random) random = plat_thread_id() * UINT64_C(0x9e3779b97f4a7c15) | 1;
    random ^= random >> 12;
    random ^= random << 25;
    random ^= random >> 27;
    if (random & (FH_SHADOW_RATE - 1)) return 0;
    const RcRegistryPosition at = vk_exec_resource_position();
    const int compute = info->bind_point == VK_PIPELINE_BIND_POINT_COMPUTE;
    *sample = (FhShadowSample){.command = ex->cb, .pipeline = ex->dc->B.pipe[compute],
        .program = ex->prog, .position = at,
        .row = {.frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED),
                .scene = at.scene, .ordinal = at.ordinal, .program = ex->prog ? ex->prog->serial : 0,
                .world_us = world, .failure_stage = UINT32_MAX}};
    return 1;
}

static TextureTableRefresh finite_shadow_plan(VkExec *ex, const VkPipeInfo *info, FhShadowSample *sample) {
    if (!sample) return named_table_prepare(ex, info);
    const uint64_t begin = kern_now_ns();
    TextureTableRefresh named = named_table_prepare(ex, info);
    const uint64_t end = kern_now_ns();
    sample->row.plan_ns += end >= begin ? end - begin : 0;
    sample->row.plan_calls++;
    sample->row.named_calls += named.cut != NULL;
    return named;
}

static int finite_shadow_identity(const GfxShader *shader, FhShadowStage *stage) {
    uint64_t words;
    const uint32_t *code = gfx_shader_spirv(shader, &words);
    const uint8_t *key = gfx_shader_key(shader), *input = gfx_shader_input_id(shader);
    if (!code || words < 5 || words > SIZE_MAX / 4 || !key || !input) return 0;
    static _Thread_local struct {
        const GfxShader *shader;
        const uint32_t *code;
        uint64_t words;
        uint8_t key[32], input[32], hash[32];
    } cache[128];
    const size_t slot = ((uintptr_t)shader >> 4 ^ (uintptr_t)shader >> 11) % (sizeof cache / sizeof cache[0]);
    if (cache[slot].shader != shader || cache[slot].code != code || cache[slot].words != words ||
        memcmp(cache[slot].key, key, 32) || memcmp(cache[slot].input, input, 32)) {
        cache[slot].shader = shader;
        cache[slot].code = code;
        cache[slot].words = words;
        memcpy(cache[slot].key, key, 32);
        memcpy(cache[slot].input, input, 32);
        rt_sha256(code, (size_t)words * sizeof *code, cache[slot].hash);
    }
    memcpy(stage->cache_key, key, 32);
    memcpy(stage->input_id, input, 32);
    memcpy(stage->translated_hash, cache[slot].hash, 32);
    stage->has_identity = 1;
    return 1;
}

static int finite_shadow_inventory(const GfxShader *shader, const FhProgram *recipe) {
    unsigned arrays = 0;
    for (int kind = GFX_RES_TEX; kind <= GFX_RES_IMG; kind++) {
        const GfxShaderRes *binding;
        const int n = gfx_shader_resources(shader, kind, &binding);
        for (int i = 0; i < n; i++) {
            const GfxShaderRes *entry = &binding[i];
            if (!entry->pool) continue;
            arrays++;
            if (!recipe) continue;
            const unsigned expected = entry->pool == 2 ? FH_SAMPLER : FH_TEXTURE;
            int found = 0;
            if (kind != GFX_RES_TEX || (entry->pool != 1 && entry->pool != 2)) return 0;
            for (unsigned j = 0; j < recipe->use_count; j++) {
                const FhUse *use = &recipe->uses[j];
                if (use->kind == expected && use->original_set == entry->set &&
                    use->original_binding == entry->binding && use->pool_size == entry->count) found = 1;
            }
            if (!found) return 0;
        }
    }
    return arrays != 0;
}

static FhShadowOutcome finite_shadow_source_reason(const FiniteHandleSource *s) {
    switch (s->refusal) {
    case FINITE_HANDLE_NO_SOURCE: return FH_SHADOW_SOURCE_MISSING;
    case FINITE_HANDLE_BINDING_MISSING: return FH_SHADOW_BINDING_MISSING;
    case FINITE_HANDLE_OUTSIDE: return FH_SHADOW_SOURCE_OUTSIDE;
    case FINITE_HANDLE_UNORDERED: return FH_SHADOW_SOURCE_UNORDERED;
    case FINITE_HANDLE_LEASE_STALE: return FH_SHADOW_SOURCE_LEASE;
    case FINITE_HANDLE_NON_HOST: return FH_SHADOW_SOURCE_NON_HOST;
    case FINITE_HANDLE_NOT_FROZEN: return FH_SHADOW_SOURCE_NOT_FROZEN;
    case FINITE_HANDLE_SCOPE_CHANGED: return FH_SHADOW_SOURCE_CHANGED;
    default: return FH_SHADOW_EVALUATOR;
    }
}

static FhShadowOutcome finite_shadow_observe(FhShadowSample *sample, VkExec *ex, const VkPipeInfo *info,
                                             const VkDescSlot *packed, uint32_t count, VkDescriptorSet pool,
                                             const VkPipeState *graphics, const GfxShader *compute) {
    FhShadowRow *row = &sample->row;
    const GfxShader *shaders[FH_SHADOW_STAGES] = {0};
    const GfxShader *possible[] = {graphics ? graphics->vs : compute,
        graphics ? graphics->fs : NULL, graphics ? graphics->ts : NULL};
    unsigned pooled = 0, identifiable = 1;
    for (unsigned i = 0; i < FH_SHADOW_STAGES; i++) {
        if (!possible[i]) continue;
        const unsigned k = row->stage_count++;
        shaders[k] = possible[i];
        FhShadowStage *stage = &row->stage[k];
        stage->stage = (uint8_t)gfx_shader_stage(shaders[k]);
        stage->pooled = finite_shadow_inventory(shaders[k], NULL);
        pooled += stage->pooled;
        const int identity = finite_shadow_identity(shaders[k], stage);
        if (!identity && stage->pooled) identifiable = 0;
    }
    if (!pool) return FH_SHADOW_PLAN_FAILED;
    if (!row->named_calls) return FH_SHADOW_NO_NAMED_CUT;
    if (sample->command != ex->cb || sample->program != ex->prog ||
        rc_registry_position_compare(sample->position, vk_exec_resource_position())) return FH_SHADOW_SCOPE;
    if (!graphics || !graphics->vs || graphics->ts || gfx_shader_stage(graphics->vs) != GFX_STAGE_VS ||
        info->bind_point != VK_PIPELINE_BIND_POINT_GRAPHICS || (info->pool & (1u << (VK_POOL_KINDS + 1))) ||
        rc_registry_position_valid(ex->dc->indirect_issue_at) || sample->pipeline != ex->dc->B.pipe[0])
        return FH_SHADOW_LAYOUT;
    if (!pooled) return FH_SHADOW_INVENTORY;
    if (!identifiable) return FH_SHADOW_SHADER_ID;

    FiniteHandleSource sources[FH_SHADOW_STAGES];
    unsigned evaluated = 0;
    for (unsigned i = 0; i < row->stage_count; i++) {
        const FhShadowStage *stage = &row->stage[i];
        if (!stage->pooled) continue;
        row->failure_stage = stage->stage;
        const FhProgram *recipe = fh_find_recipe(fh_field_recipes, fh_field_recipe_count,
                                                 stage->cache_key, stage->translated_hash);
        if (!recipe) return FH_SHADOW_NO_RECIPE;
        if (!recipe->use_count) return FH_SHADOW_UNRESOLVED;
        if (!finite_shadow_inventory(shaders[i], recipe)) return FH_SHADOW_INVENTORY;
        if (effect_selected_shader(ex, nvn_stage_of(stage->stage)) != shaders[i]) return FH_SHADOW_EFFECT_SHADER;
        FiniteHandleSource *source = &sources[evaluated++];
        if (!finite_handle_source_begin(source, ex, info, packed, count, stage->stage))
            return source->refusal ? finite_shadow_source_reason(source) : FH_SHADOW_SOURCE_BEGIN;
        FhResult result;
        if (!fh_evaluate(recipe, finite_handle_source_word, source, &result))
            return finite_shadow_source_reason(source);
        row->handles += result.count;
    }
    for (unsigned i = 0; i < evaluated; i++) {
        if (!finite_handle_source_current(&sources[i])) {
            row->failure_stage = sources[i].stage;
            return FH_SHADOW_SOURCE_CHANGED;
        }
    }
    row->failure_stage = UINT32_MAX;
    return FH_SHADOW_RESOLVED;
}

static void finite_shadow_finish(FhShadowSample *sample, VkExec *ex, const VkPipeInfo *info,
                                 const VkDescSlot *packed, uint32_t count, VkDescriptorSet pool,
                                 const VkPipeState *graphics, const GfxShader *compute) {
    if (!sample || __atomic_load_n(&finite_shadow.closed, __ATOMIC_RELAXED)) return;
    const uint64_t begin = kern_now_ns();
    sample->row.outcome = finite_shadow_observe(sample, ex, info, packed, count, pool, graphics, compute);
    const uint64_t end = kern_now_ns();
    sample->row.shadow_ns = end >= begin ? end - begin : 0;
    if (sample->row.outcome != FH_SHADOW_RESOLVED) sample->row.handles = 0;
    const unsigned index = __atomic_fetch_add(&finite_shadow.attempted, 1, __ATOMIC_RELAXED);
    if (index >= FH_SHADOW_LIMIT) return;
    finite_shadow.rows[index] = sample->row;
    __atomic_store_n(&finite_shadow.ready[index], 1, __ATOMIC_RELEASE);
}

static void finite_shadow_hex(FILE *file, const uint8_t *bytes) {
    static const char hex[] = "0123456789abcdef";
    char out[64];
    for (unsigned i = 0; i < 32; i++) {
        out[2 * i] = hex[bytes[i] >> 4];
        out[2 * i + 1] = hex[bytes[i] & 15];
    }
    fwrite(out, 1, sizeof out, file);
}

void vk_finite_handle_shadow_write(void) {
    if (__atomic_load_n(&finite_shadow.state, __ATOMIC_ACQUIRE) != 2 ||
        __atomic_exchange_n(&finite_shadow.closed, 1, __ATOMIC_ACQ_REL)) return;
    static const char *const outcome[FH_SHADOW_OUTCOMES] = {
        "resolved", "plan-failed", "no-named-cut", "scope-changed", "unsupported-layout", "inventory",
        "shader-identity", "recipe-missing", "shader-unresolved", "effect-shader", "source-begin",
        "source-missing", "binding-missing", "outside", "unordered", "lease-stale", "non-host",
        "not-frozen", "source-changed", "evaluator",
    };
    struct {
        uint64_t calls, named_calls, plan_ns, shadow_ns;
        unsigned samples;
    } groups[FH_SHADOW_OUTCOMES] = {0};
    const unsigned attempted = __atomic_load_n(&finite_shadow.attempted, __ATOMIC_ACQUIRE);
    const unsigned cap = attempted < FH_SHADOW_LIMIT ? attempted : FH_SHADOW_LIMIT;
    unsigned stored = 0;
    FILE *file = fopen(finite_shadow.path, "wb");
    if (file) fputs("frame,world_us,scene,ordinal,program,calls,named_calls,plan_ns,shadow_ns,handles,outcome,failure_stage,stages\n", file);
    for (unsigned i = 0; i < cap; i++) {
        if (!__atomic_load_n(&finite_shadow.ready[i], __ATOMIC_ACQUIRE)) continue;
        const FhShadowRow *row = &finite_shadow.rows[i];
        const unsigned group = row->outcome;
        groups[group].samples++;
        groups[group].calls += row->plan_calls;
        groups[group].named_calls += row->named_calls;
        groups[group].plan_ns += row->plan_ns;
        groups[group].shadow_ns += row->shadow_ns;
        stored++;
        if (!file) continue;
        fprintf(file, "%llu,%lld,%llu,%llu,%llu,%u,%u,%llu,%llu,%u,%s,%d,",
                (unsigned long long)row->frame, (long long)row->world_us, (unsigned long long)row->scene,
                (unsigned long long)row->ordinal, (unsigned long long)row->program, row->plan_calls, row->named_calls,
                (unsigned long long)row->plan_ns, (unsigned long long)row->shadow_ns, row->handles, outcome[group],
                row->failure_stage == UINT32_MAX ? -1 : (int)row->failure_stage);
        for (unsigned j = 0; j < row->stage_count; j++) {
            const FhShadowStage *stage = &row->stage[j];
            if (j) fputc('|', file);
            fprintf(file, "%u:%u:", stage->stage, stage->pooled);
            if (!stage->has_identity) {
                fputc('-', file);
                continue;
            }
            finite_shadow_hex(file, stage->input_id);
            fputc(':', file);
            finite_shadow_hex(file, stage->cache_key);
            fputc(':', file);
            finite_shadow_hex(file, stage->translated_hash);
        }
        fputc('\n', file);
    }
    int written = file && !ferror(file);
    if (file && fclose(file)) written = 0;
    rt_log("finite handle shadow: rate=%u attempted=%u stored=%u complete=%d written=%d",
           FH_SHADOW_RATE, attempted, stored, attempted == stored && written, written);
    for (unsigned i = 0; i < FH_SHADOW_OUTCOMES; i++) {
        if (!groups[i].samples) continue;
        rt_log("finite handle shadow: outcome=%s samples=%u plan_calls=%llu named_calls=%llu plan_ns=%llu shadow_ns=%llu",
               outcome[i], groups[i].samples, (unsigned long long)groups[i].calls, (unsigned long long)groups[i].named_calls,
               (unsigned long long)groups[i].plan_ns, (unsigned long long)groups[i].shadow_ns);
    }
}
