#include <stdint.h>
#include "gfx.h"
static _Thread_local unsigned pool_probe_refusal, pool_probe_op, pool_probe_at;
#include "strict_pool_instrumented.h"

static int no_word(void *context, int kind, const GfxShaderRes *resource, uint32_t offset, uint32_t *value) {
    (void)context; (void)kind; (void)resource; (void)offset; (void)value;
    return 0;
}

static int synthetic_read(void *context, const GfxShaderRes *source, const uint8_t **data, uint32_t *size) {
    (void)source;
    *data = context;
    *size = 64;
    return 1;
}

__declspec(dllexport) unsigned pool_proof(const uint32_t *words, uint64_t count,
    const GfxShaderRes *tex, unsigned ntex, const GfxShaderRes *uniform, unsigned nubo,
    const GfxShaderRes *storage, unsigned nssbo, unsigned *report, int domain_only) {
    const GfxShaderRes *resources[GFX_RES_KINDS] = {uniform, storage, tex, NULL};
    const int counts[GFX_RES_KINDS] = {(int)nubo, (int)nssbo, (int)ntex, 0};
    pool_probe_refusal = 0;
    ShaderPoolIndices *plan = domain_only ? shader_pool_indices_build_mode(words, count, resources, counts, 1) :
        shader_pool_indices_build(words, count, resources, counts);
    if (!plan) { report[0] = pool_probe_refusal; report[1] = pool_probe_op; report[2] = pool_probe_at; return 0; }
    report[0] = plan->result_count;
    report[1] = plan->domain_source ? plan->domain_source->binding : 0;
    report[2] = plan->domain_maximum;
    report[3] = plan->domain_base_word;
    report[4] = plan->domain_address;
    report[5] = plan->sampler_modes;
    GfxShaderPoolIndex output[GFX_SHADER_POOL_INDEX_LIMIT];
    uint32_t found = 0;
    uint32_t illustrative[16] = {113, 113, 0, 19, 41, 0, 0, 59};
    int result = plan->domain_source ?
        shader_pool_domain_eval(plan, synthetic_read, no_word, illustrative, output, GFX_SHADER_POOL_INDEX_LIMIT, &found, NULL) :
        shader_pool_indices_eval(plan, no_word, NULL, output, GFX_SHADER_POOL_INDEX_LIMIT, &found);
    report[6] = result;
    report[7] = found;
    for (unsigned i=0; i<found; ++i) {
        report[8+i*2] = output[i].type;
        report[9+i*2] = output[i].index;
    }
    const unsigned type = plan->domain_source ? 2 : 1;
    free(plan);
    return type;
}
