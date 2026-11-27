"""Compose residual startup and renderer allocations over the accepted Vulkan inputs."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def edit(text, old, new, n=1):
    assert text.count(old) == n, old
    return text.replace(old, new)


def cache_file(text):
    text = edit(text,
        "static inline void *cache_file_read(const char *path, uint64_t min, uint64_t cap, uint64_t *len, int *why) {",
        """typedef void *(*CacheFileAllocate)(size_t, void *);
typedef void (*CacheFileRelease)(void *, void *);

static inline void *cache_file_read_owned(const char *path, uint64_t min, uint64_t cap, uint64_t *len, int *why,
                                         CacheFileAllocate allocate, CacheFileRelease release, void *context) {""")
    text = edit(text, "!(data = malloc((size_t)n))", "!(data = allocate ? allocate((size_t)n, context) : malloc((size_t)n))")
    text = edit(text, "        else free(data), data = NULL, *why = CACHE_FILE_READ_FAIL;",
        """        else {
            if (release) release(data, context);
            else free(data);
            data = NULL;
            *why = CACHE_FILE_READ_FAIL;
        }""")
    return text + """
static inline void *cache_file_read(const char *path, uint64_t min, uint64_t cap, uint64_t *len, int *why) {
    return cache_file_read_owned(path, min, cap, len, why, NULL, NULL, NULL);
}
"""


def pipeline(text):
    text = edit(text, "    uint64_t cache_loaded;", "    uint8_t cache_deferred[2];\n    uint64_t cache_loaded;")
    text = edit(text, "static int cache_over_cap;", '#include "vk_pipeline_cache_budget.inc"\n\nstatic int cache_over_cap;')
    text = edit(text, "static void *cache_data_read(VkCtx *c, const char *path, size_t *size) {",
                     "static void *cache_data_read(VkCtx *c, const char *path, size_t *size, PipeCacheBlob *blob) {")
    text = edit(text, "    void *data = cache_file_read(path, sizeof(VkPipelineCacheHeaderVersionOne), cap, &len, &why);",
        """    void *data = cache_file_read_owned(path, sizeof(VkPipelineCacheHeaderVersionOne), cap, &len, &why,
                                       pipe_cache_blob_allocate, pipe_cache_blob_free, blob);""")
    text = edit(text, "        else if (why != CACHE_FILE_NONE)",
        """        else if (blob->refused)
            rt_log("vk_pipeline: %s (%llu bytes) deferred for shared cache input capacity",
                   path, (unsigned long long)len);
        else if (why != CACHE_FILE_NONE)""")
    text = edit(text, "        free(data);\n        return NULL;\n    }\n    *size = (size_t)len;",
                     "        pipe_cache_blob_free(data, blob);\n        return NULL;\n    }\n    *size = (size_t)len;")
    text = edit(text, "static VkPipelineCache cache_make(VkCtx *c, const void *data, size_t size, size_t *kept) {",
        """static VkPipelineCache cache_make(VkCtx *c, void *data, size_t size, size_t *kept,
                                      PipeCacheBlob *blob, int *deferred) {""")
    text = edit(text, "    if (vkCreatePipelineCache(c->device, &ci, NULL, &cache) != VK_SUCCESS) {",
        """    int pressure = 0;
    VkResult result = pipe_cache_driver_create(c->device, &ci, &cache, &pressure);
    pipe_cache_blob_free(data, blob);
    if (result != VK_SUCCESS) cache = VK_NULL_HANDLE;
    if (result != VK_SUCCESS && size) {
        if (deferred) *deferred = 1;
        if (pressure)
            rt_log("vk_pipeline: driver cache import of %llu bytes deferred for shared capacity", (unsigned long long)size);
        else rt_log("vk_pipeline: driver cache import failed (%d); using an empty cache for this run", (int)result);""")
    text = edit(text, "        if (vkCreatePipelineCache(c->device, &ci, NULL, &cache) != VK_SUCCESS) cache = VK_NULL_HANDLE;",
        """        if (pipe_cache_driver_create(c->device, &ci, &cache, NULL) != VK_SUCCESS) cache = VK_NULL_HANDLE;""")
    text = edit(text,
        """    void *data = cache_data_read(c, P.cache_path, &size);
    int base_over = cache_over_cap;   // an oversized file is never read again: the play file takes its place at once
    P.cache = cache_make(c, data, size, &kept);
    free(data);""",
        """    PipeCacheBlob base_blob = {0};
    int base_pressure = 0;
    void *data = cache_data_read(c, P.cache_path, &size, &base_blob);
    int base_over = cache_over_cap;   // an oversized file is never read again: the play file takes its place at once
    P.cache = cache_make(c, data, size, &kept, &base_blob, &base_pressure);
    P.cache_deferred[0] = base_blob.refused || base_blob.allocation_failed || base_pressure;
    if (P.cache_deferred[0]) size = 0;""")
    text = edit(text,
        """    void *pdata = cache_data_read(c, P.play_path, &psize);
    VkPipelineCache play = psize || on ? cache_make(c, pdata, psize, &pkept) : VK_NULL_HANDLE;
    free(pdata);""",
        """    PipeCacheBlob play_blob = {0};
    int play_pressure = 0;
    void *pdata = cache_data_read(c, P.play_path, &psize, &play_blob);
    VkPipelineCache play = psize || on ? cache_make(c, pdata, psize, &pkept, &play_blob, &play_pressure) : VK_NULL_HANDLE;
    P.cache_deferred[1] = play_blob.refused || play_blob.allocation_failed || play_pressure;
    if (P.cache_deferred[1]) psize = 0;""")
    text = edit(text, "    int fold = play && psize && (!on || psize >= fold_at || base_over);",
        """    int fold = play && psize && !P.cache_deferred[0] && !P.cache_deferred[1] && (!on || psize >= fold_at || base_over);""")
    text = edit(text, "vkMergePipelineCaches(c->device, P.cache, 1, &play)",
                     "pipe_cache_driver_merge(c->device, P.cache, play)", 2)
    text = edit(text, "cache_make(c, NULL, 0, &pkept)", "cache_make(c, NULL, 0, &pkept, NULL, NULL)")
    text = edit(text, "vkMergePipelineCaches(P.device, P.play ? P.play : P.cache, 1, &own)",
                     "pipe_cache_driver_merge(P.device, P.play ? P.play : P.cache, own)")
    text = edit(text, "vkCreatePipelineCache(P.device, &oci, NULL, &own)",
                     "pipe_cache_driver_create(P.device, &oci, &own, NULL)")
    text = edit(text, "    if (!cache) return 1;\n    uint64_t until",
                     "    if (!cache || P.cache_deferred[which]) return 1;\n    uint64_t until")
    text = edit(text, "    int got = sized && !same && (data = malloc(size)) && vkGetPipelineCacheData(P.device, cache, &size, data) == VK_SUCCESS;",
        """    PipeCacheBlob save = {0};
    int got = sized && !same && (data = pipe_cache_blob_allocate(size, &save)) &&
        vkGetPipelineCacheData(P.device, cache, &size, data) == VK_SUCCESS;""")
    text = edit(text, "    free(data);\n    return failed ? -1 : 1;",
                     "    pipe_cache_blob_free(data, &save);\n    return failed ? -1 : 1;")
    text = edit(text, "vkDestroyPipelineCache(c->device, play, NULL)", "pipe_cache_driver_destroy(c->device, play)")
    text = edit(text, "vkDestroyPipelineCache(P.device, own, NULL)", "pipe_cache_driver_destroy(P.device, own)")
    text = edit(text, "    if (P.cache) vkDestroyPipelineCache(P.device, P.cache, NULL);",
                     "    pipe_cache_driver_destroy(P.device, P.cache);")
    text = edit(text, "    if (P.play) vkDestroyPipelineCache(P.device, P.play, NULL);",
                     "    pipe_cache_driver_destroy(P.device, P.play);")
    return text


def astc(text):
    text = edit(text, "static int create_pipeline(VkCtx *c) {", "static int create_pipeline_admitted(VkCtx *c) {")
    text = edit(text, "// NX2NAVI_ASTC_BC=1:",
        """static void astc_helpers_destroy(VkCtx *c) {
    if (G.pipe) vkDestroyPipeline(c->device, G.pipe, NULL);
    if (G.bc_pipe) vkDestroyPipeline(c->device, G.bc_pipe, NULL);
    if (G.bc1_pipe) vkDestroyPipeline(c->device, G.bc1_pipe, NULL);
    if (G.layout) vkDestroyPipelineLayout(c->device, G.layout, NULL);
    if (G.dsl) vkDestroyDescriptorSetLayout(c->device, G.dsl, NULL);
    if (G.tab) resource_core_vma_destroy_buffer(c->vma, G.tab, G.tab_alloc);
    G.pipe = G.bc_pipe = G.bc1_pipe = VK_NULL_HANDLE;
    G.layout = VK_NULL_HANDLE;
    G.dsl = VK_NULL_HANDLE;
    G.tab = VK_NULL_HANDLE;
    G.tab_alloc = NULL;
}

static int astc_pipeline_reserve(RcBudgetTicket *ticket) {
    RcAdmissionVector cost = {{0}};
    cost.amount[RC_BUDGET_RAM] = cost.amount[RC_BUDGET_COMMIT] = UINT64_C(64) << 20;
    return resource_core_budget_reserve(RC_BUDGET_PIPELINE, 1, &cost, ticket) == RC_ADMISSION_OK;
}

static void astc_pipeline_settle(RcBudgetTicket *ticket, const char *role, int result) {
    if (resource_core_budget_opaque_done(ticket) != RC_ADMISSION_OK)
        rt_fatal("vk: ASTC pipeline estimate settlement failed");
    resource_core_budget_refresh();
    if (rt_knob("RESIDUAL_BUDGET_OBS", "0"))
        rt_log("vk: ASTC helper admission role=%s estimated_bytes=%llu result=%d",
               role, (unsigned long long)(UINT64_C(64) << 20), result);
}

static int create_pipeline(VkCtx *c) {
    RcBudgetTicket ticket = {0};
    if (!astc_pipeline_reserve(&ticket)) return 0;
    int ready = create_pipeline_admitted(c);
    if (!ready) astc_helpers_destroy(c);
    astc_pipeline_settle(&ticket, "decoder", ready ? VK_SUCCESS : VK_ERROR_INITIALIZATION_FAILED);
    return ready;
}

// NX2NAVI_ASTC_BC=1:""")
    text = edit(text, "static VkResult bc_pipeline(VkCtx *c, int bc1, VkPipeline *out) {",
                     "static VkResult bc_pipeline_admitted(VkCtx *c, int bc1, VkPipeline *out) {")
    text = edit(text, "static int create_bc_pipeline(VkCtx *c) {",
        """static VkResult bc_pipeline(VkCtx *c, int bc1, VkPipeline *out) {
    RcBudgetTicket ticket = {0};
    if (!astc_pipeline_reserve(&ticket)) return VK_NOT_READY;
    VkResult result = bc_pipeline_admitted(c, bc1, out);
    astc_pipeline_settle(&ticket, bc1 ? "bc1" : "bc3", result);
    return result;
}

static int create_bc_pipeline(VkCtx *c) {""")
    text = edit(text,
        """    if (c && G.dev == c->device) {
        if (G.pipe) vkDestroyPipeline(c->device, G.pipe, NULL);
        if (G.bc_pipe) vkDestroyPipeline(c->device, G.bc_pipe, NULL);
        if (G.layout) vkDestroyPipelineLayout(c->device, G.layout, NULL);
        if (G.dsl) vkDestroyDescriptorSetLayout(c->device, G.dsl, NULL);
        if (G.tab) resource_core_vma_destroy_buffer(c->vma, G.tab, G.tab_alloc);
    }""",
        """    if (c && G.dev == c->device) {
        astc_helpers_destroy(c);
        resource_core_budget_refresh();
    }""")
    return text


def pool_marks(text):
    text = edit(text, "static void pool_marks_make(void) {\n    VkCtx *c = vk_ctx();",
        """static void pool_marks_make(void) {
    VkCtx *c = vk_ctx();
    const RcVmaRequest admission = {.producer = RC_BUDGET_BUFFER, .required = 1};""")
    text = edit(text, "vmaCreateBuffer(c->vma, &bi, &ai, &PL.marks, &PL.marks_alloc, NULL)",
                     "resource_core_vma_create_buffer(&admission, c->vma, &bi, &ai, &PL.marks, &PL.marks_alloc, NULL, NULL)")
    text = edit(text, "        if (vmaCreateBuffer(c->vma, &bi, &hi, &PL.rb[i].buf, &PL.rb[i].alloc, &info) != VK_SUCCESS || !info.pMappedData)\n"
                     '            rt_fatal("vk: the texture pool marks read-back buffer failed");',
        """        if (resource_core_vma_create_buffer(&admission, c->vma, &bi, &hi, &PL.rb[i].buf, &PL.rb[i].alloc,
                                            &info, NULL) != VK_SUCCESS || !info.pMappedData) {
            pool_marks_release(c);
            rt_fatal("vk: the texture pool marks read-back buffer failed");
        }""")
    text = edit(text, "    vmaDestroyBuffer(c->vma, PL.marks, PL.marks_alloc);",
                     "    resource_core_vma_destroy_buffer(c->vma, PL.marks, PL.marks_alloc);")
    text = edit(text, "vmaDestroyBuffer(c->vma, PL.rb[i].buf, PL.rb[i].alloc)",
                     "resource_core_vma_destroy_buffer(c->vma, PL.rb[i].buf, PL.rb[i].alloc)")
    text = edit(text,
        """    for (int i = 0; i < MARKS_RB; i++)
        if (PL.rb[i].buf) resource_core_vma_destroy_buffer(c->vma, PL.rb[i].buf, PL.rb[i].alloc), PL.rb[i].buf = VK_NULL_HANDLE;
    PL.marks = VK_NULL_HANDLE;
}""",
        """    for (int i = 0; i < MARKS_RB; i++)
        if (PL.rb[i].buf) resource_core_vma_destroy_buffer(c->vma, PL.rb[i].buf, PL.rb[i].alloc), PL.rb[i].buf = VK_NULL_HANDLE;
    PL.marks = VK_NULL_HANDLE;
    if (rt_knob("RESIDUAL_BUDGET_OBS", "0")) rt_log("resource-core pool-marks destroyed");
}""")
    return edit(text, "    __atomic_store_n(&PL.marks_ready, 1, __ATOMIC_RELEASE);",
        """    if (rt_knob("RESIDUAL_BUDGET_OBS", "0"))
        rt_log("resource-core pool-marks materialized buffers=%d requested_bytes=%llu",
               MARKS_RB + 1, (unsigned long long)bi.size * (MARKS_RB + 1));
    __atomic_store_n(&PL.marks_ready, 1, __ATOMIC_RELEASE);""")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("--output", type=Path, default=HERE / "lane")
    args = parser.parse_args()
    parent = args.parent.resolve(strict=True)
    hashes = json.loads((parent / "input-manifest.json").read_bytes())["effective_source_inputs"]
    lane = args.output
    (lane / "runtime").mkdir(parents=True, exist_ok=True)
    files = {}
    sources = {
        "vk_cache_file.h": cache_file,
        "vk_pipeline.c": pipeline,
        "vk_astc.c": astc,
        "vk_exec_draw.c": pool_marks,
    }
    for name, transform in sources.items():
        label = f"runtime/{name}"
        match = next(path for path in (parent / "inputs" / label, *parent.glob(f"baseline-*/{label}"))
                     if path.is_file() and sha256(path.read_bytes()).hexdigest() == hashes[label])
        raw = match.read_bytes()
        changed = transform(raw.decode("utf-8")).encode("utf-8")
        (lane / label).write_bytes(changed)
        files[label] = {"parent": hashes[label], "candidate": sha256(changed).hexdigest()}
    label = "runtime/vk_pipeline_cache_budget.inc"
    helper = (HERE / label).read_bytes()
    (lane / label).write_bytes(helper)
    files[label] = {"candidate": sha256(helper).hexdigest()}
    (lane / "composition-manifest.json").write_text(json.dumps({
        "files": files, "rebuild_units": ["vk_pipeline.c", "vk_astc.c", "vk_exec_draw.c"],
    }, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
