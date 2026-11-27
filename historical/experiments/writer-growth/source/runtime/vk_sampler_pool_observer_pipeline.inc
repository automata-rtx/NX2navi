#include "vk_pool_image_domain_observer.h"

// Carry only exact final module identity and a bounded optional copy until a real issue selects it.
enum { OBS_SAMPLER_MODULES = 8192, OBS_SAMPLER_PIPELINES = 16384, OBS_SAMPLER_ARTIFACTS = 512,
       OBS_SAMPLER_BLOB_BYTES = 24 << 20, OBS_SAMPLER_MODULE_BYTES = 256 << 10, OBS_SAMPLER_DUMPS = 8 };
typedef struct { uintptr_t handle; SamplerPoolModuleObservation module; } SamplerObservedNative;
typedef struct { uint32_t at, size; uint8_t digest[32]; int dumped; } SamplerObservedArtifact;
static PlatMutex sampler_native_obs_lock = PLAT_MUTEX_INIT;
static SamplerObservedNative sampler_native_obs_modules[OBS_SAMPLER_MODULES];
static SamplerObservedNative sampler_native_obs_pipelines[OBS_SAMPLER_PIPELINES];
static SamplerObservedArtifact sampler_native_obs_artifacts[OBS_SAMPLER_ARTIFACTS];
static uint8_t *sampler_native_obs_bytes;
static uint32_t sampler_native_obs_count, sampler_native_obs_used, sampler_native_obs_dumps;

static unsigned sampler_native_obs_index(uintptr_t handle, unsigned mask) {
    uint64_t x = handle;
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    return (unsigned)(x ^ (x >> 33)) & mask;
}

static void sampler_native_obs_store(SamplerObservedNative *table, unsigned count, uintptr_t handle,
                                     SamplerPoolModuleObservation module) {
    table[sampler_native_obs_index(handle, count - 1)] = (SamplerObservedNative){handle, module};
}

static SamplerPoolModuleObservation sampler_native_obs_get(const SamplerObservedNative *table, unsigned count,
                                                           uintptr_t handle) {
    SamplerObservedNative found = table[sampler_native_obs_index(handle, count - 1)];
    return handle && found.handle == handle ? found.module : (SamplerPoolModuleObservation){0};
}

// A native set-2 sampler declaration is a coarse filter for retained diagnostics. Sample proof runs offline.
static int sampler_observed_module_candidate(const uint32_t *words, uint64_t size) {
    uint32_t set_two[32], binding_sampler[16];
    unsigned sets = 0, bindings = 0;
    for (uint64_t i = 5; i < size;) {
        const uint32_t op = words[i] & 0xffff, len = words[i] >> 16;
        if (!len || len > size - i || op == SPV_OP_FUNCTION) break;
        if (op == SPV_OP_DECORATE && len >= 4) {
            if (words[i + 2] == SPV_DEC_DESCRIPTOR_SET && words[i + 3] == 2 && sets < sizeof set_two / sizeof *set_two)
                set_two[sets++] = words[i + 1];
            if (words[i + 2] == SPV_DEC_BINDING && words[i + 3] == VK_POOL_KINDS &&
                bindings < sizeof binding_sampler / sizeof *binding_sampler) binding_sampler[bindings++] = words[i + 1];
        }
        i += len;
    }
    for (unsigned i = 0; i < sets; ++i)
        for (unsigned j = 0; j < bindings; ++j)
            if (set_two[i] == binding_sampler[j]) return 1;
    return 0;
}

static uint32_t sampler_observer_artifact(const uint32_t *words, const SamplerPoolModuleObservation *module) {
    for (uint32_t i = 0; i < sampler_native_obs_count; ++i)
        if (!memcmp(sampler_native_obs_artifacts[i].digest, module->digest, sizeof module->digest)) return i + 1;
    if (module->bytes > OBS_SAMPLER_MODULE_BYTES ||
        module->bytes > OBS_SAMPLER_BLOB_BYTES - sampler_native_obs_used ||
        sampler_native_obs_count == OBS_SAMPLER_ARTIFACTS) return 0;
    if (!sampler_native_obs_bytes && !(sampler_native_obs_bytes = malloc(OBS_SAMPLER_BLOB_BYTES))) return 0;
    SamplerObservedArtifact *a = &sampler_native_obs_artifacts[sampler_native_obs_count++];
    *a = (SamplerObservedArtifact){.at = sampler_native_obs_used, .size = module->bytes};
    memcpy(a->digest, module->digest, sizeof a->digest);
    memcpy(sampler_native_obs_bytes + a->at, words, a->size);
    sampler_native_obs_used += a->size;
    return sampler_native_obs_count;
}

static void sampler_pool_observer_module(VkShaderModule module, const uint32_t *words, uint64_t count) {
    if (!sampler_pool_observer_on() && !vk_pool_image_domain_observer_on()) return;
    SamplerPoolModuleObservation observed = {0};
    if (count <= UINT32_MAX / 4 && sampler_observed_module_candidate(words, count)) {
        observed.bytes = (uint32_t)(count * 4);
        rt_sha256(words, observed.bytes, observed.digest);
    }
    plat_mutex_lock(&sampler_native_obs_lock);
    if (observed.bytes && sampler_pool_observer_on())
        observed.artifact = sampler_observer_artifact(words, &observed);
    sampler_native_obs_store(sampler_native_obs_modules, OBS_SAMPLER_MODULES, (uintptr_t)module, observed);
    plat_mutex_unlock(&sampler_native_obs_lock);
}

static int sampler_observer_prefer(SamplerPoolModuleObservation candidate, SamplerPoolModuleObservation previous) {
    if (!candidate.bytes) return 0;
    if (!previous.bytes) return 1;
    if (candidate.artifact && !previous.artifact) return 1;
    return (!previous.artifact || candidate.artifact) &&
        candidate.stage == VK_SHADER_STAGE_FRAGMENT_BIT && previous.stage != VK_SHADER_STAGE_FRAGMENT_BIT;
}

static void sampler_pool_observer_pipeline(VkPipeline pipeline, const VkGraphicsPipelineCreateInfo *create) {
    if (!sampler_pool_observer_on() && !vk_pool_image_domain_observer_on()) return;
    SamplerPoolModuleObservation chosen = {0};
    plat_mutex_lock(&sampler_native_obs_lock);
    for (uint32_t i = 0; i < create->stageCount; ++i) {
        const VkPipelineShaderStageCreateInfo *stage = &create->pStages[i];
        SamplerPoolModuleObservation module = sampler_native_obs_get(sampler_native_obs_modules, OBS_SAMPLER_MODULES,
                                                                      (uintptr_t)stage->module);
        module.stage = stage->stage;
        if (sampler_observer_prefer(module, chosen)) chosen = module;
    }
    for (const VkBaseInStructure *p = create->pNext; p; p = p->pNext) {
        if (p->sType != VK_STRUCTURE_TYPE_PIPELINE_LIBRARY_CREATE_INFO_KHR) continue;
        const VkPipelineLibraryCreateInfoKHR *libraries = (const VkPipelineLibraryCreateInfoKHR *)p;
        for (uint32_t i = 0; i < libraries->libraryCount; ++i) {
            SamplerPoolModuleObservation module = sampler_native_obs_get(sampler_native_obs_pipelines,
                OBS_SAMPLER_PIPELINES, (uintptr_t)libraries->pLibraries[i]);
            if (sampler_observer_prefer(module, chosen)) chosen = module;
        }
    }
    sampler_native_obs_store(sampler_native_obs_pipelines, OBS_SAMPLER_PIPELINES, (uintptr_t)pipeline, chosen);
    plat_mutex_unlock(&sampler_native_obs_lock);
}

SamplerPoolModuleObservation sampler_pool_observer_pipeline_module(VkPipeline pipeline) {
    plat_mutex_lock(&sampler_native_obs_lock);
    SamplerPoolModuleObservation selected = sampler_native_obs_get(sampler_native_obs_pipelines,
        OBS_SAMPLER_PIPELINES, (uintptr_t)pipeline);
    plat_mutex_unlock(&sampler_native_obs_lock);
    return selected;
}

int sampler_pool_observer_dump_module(const SamplerPoolModuleObservation *module, char hex_digest[65]) {
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < sizeof module->digest; ++i) {
        hex_digest[2*i] = hex[module->digest[i] >> 4];
        hex_digest[2*i+1] = hex[module->digest[i] & 15];
    }
    hex_digest[64] = '\0';
    if (!module->artifact) return 0;
    const char *dir = cfg_get("NX2NAVI_SAMPLER_POOL_OBS_DIR");
    if (!dir || !*dir) return 0;
    char path[2048];
    int length = snprintf(path, sizeof path, "%s/%s.spv", dir, hex_digest);
    if (length < 0 || (size_t)length >= sizeof path) return 0;
    plat_mutex_lock(&sampler_native_obs_lock);
    SamplerObservedArtifact *a = &sampler_native_obs_artifacts[module->artifact - 1];
    int state = a->dumped;
    if (!state && sampler_native_obs_dumps < OBS_SAMPLER_DUMPS) {
        a->dumped = -1;
        sampler_native_obs_dumps++;
    } else {
        plat_mutex_unlock(&sampler_native_obs_lock);
        return state > 0;
    }
    plat_mutex_unlock(&sampler_native_obs_lock);
    int written = plat_file_write_atomic(path, sampler_native_obs_bytes + a->at, a->size);
    plat_mutex_lock(&sampler_native_obs_lock);
    a->dumped = written ? 1 : -1;
    plat_mutex_unlock(&sampler_native_obs_lock);
    return written;
}
