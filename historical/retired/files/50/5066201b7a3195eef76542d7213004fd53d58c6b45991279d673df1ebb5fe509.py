"""Add a private dedicated-arena pressure cap and numeric Vulkan oracle."""

from hashlib import sha256
import json
from pathlib import Path
import runpy


HERE = Path(__file__).resolve().parent
LANE = HERE / 'based-on-6b97/runtime'
PARENT = HERE.with_name('resource-core-hybrid-area-result-cadence')
edit = runpy.run_path(str(HERE / 'compose.py'))['edit']


def budget(source):
    source = edit(source, '    platform_sample(&next);', '''    platform_sample(&next);
    extern int focused_reclaim_sample(uint32_t *, uint64_t *);
    uint32_t domain;
    uint64_t destroyed;
    if (focused_reclaim_sample(&domain, &destroyed) && (next.known_mask & (1u << domain))) {
        // Test-only ceiling below actual sampled availability. It advances only after the selected native destructor.
        const uint64_t value = next.total.amount[domain] / 128;
        const uint64_t floor = domain == RC_BUDGET_COMMIT ? clamp_bytes(value, 128 * MIB, 512 * MIB) :
                                                           clamp_bytes(value, 32 * MIB, 128 * MIB);
        const uint64_t ceiling = floor + destroyed;
        if (next.free.amount[domain] > ceiling) next.free.amount[domain] = ceiling;
    }''')
    return source + '''
void focused_reclaim_refresh(void) {
    budget_lock();
    init_locked();
    sample_locked(2);
    budget_unlock();
}
'''


def arena(source):
    source = edit(source, '''    regular_payload_free(arena->cpu, &arena->cpu_budget);
    free(arena);''', '''    regular_payload_free(arena->cpu, &arena->cpu_budget);
    extern void focused_reclaim_arena_destroyed(const void *);
    focused_reclaim_arena_destroyed(arena);
    free(arena);''')
    source = edit(source, '''        VmaAllocationInfo info;
        RcVmaDependency dependency = {0};''', '''        extern int focused_reclaim_dedicated(void);
        if (focused_reclaim_dedicated()) ai.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;
        VmaAllocationInfo info;
        RcVmaDependency dependency = {0};''')
    return source + '''
void *focused_reclaim_create_arena(uint64_t size, VkBuffer *buffer, VmaAllocation *allocation, uint8_t **bytes) {
    Arena *arena = arena_get(size, 0, NULL, 0);
    if (!arena) return NULL;
    *buffer = arena->buf;
    *allocation = arena->alloc;
    *bytes = arena->map;
    return arena;
}
'''


def texture(source):
    return source + '''
VkResult focused_reclaim_required_image(uint32_t expected_heap, VkImage *image, VmaAllocation *memory) {
    const VkImageCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {260, 260, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
    const VmaAllocationCreateInfo allocation = {.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE,
        .flags = VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT};
    const VkCtx *context = vk_ctx();
    uint32_t type;
    VkResult placement = vmaFindMemoryTypeIndexForImageInfo(context->vma, &create, &allocation, &type);
    if (placement != VK_SUCCESS || context->mem_props.memoryTypes[type].heapIndex != expected_heap)
        return VK_ERROR_FEATURE_NOT_PRESENT;
    printf("required-reclaim-image-placement: type=%u heap=%u\\n", type, expected_heap);
    lock();
    VkResult result = texture_image_allocate(vk_ctx(), &create, &allocation, image, memory, 1, "fixture required", NULL);
    unlock();
    return result;
}
'''


def texture_failure(source):
    return edit(source, '    RcBudgetSnapshot sample;\n', '''    extern int focused_reclaim_check_refusal(const VkImageCreateInfo *);
    if (focused_reclaim_check_refusal(image)) return result;
    RcBudgetSnapshot sample;
''')


def probe(source):
    source = edit(source, 'int probe_vkexec(void) {', '#include "focused_reclaim_probe.inc"\n\nint probe_vkexec(void) {')
    return edit(source, '    uint64_t first = 0, last = 0;', '''    const char *reclaim_mode = getenv("NX2NAVI_PROBE_REQUIRED_RECLAIM");
    if (reclaim_mode) {
        const int bad = focused_reclaim_test(b, guest, (unsigned)atoi(reclaim_mode));
        b->finish();
        // This fixture allocates snapshot owners before any ordinary draw initializes its context.
        vk_usnap_shutdown();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
    uint64_t first = 0, last = 0;''')


def main():
    base = PARENT / 'baseline-d2ce226d/runtime'
    accepted = PARENT / 'inputs/runtime'
    expected = json.loads((PARENT / 'input-manifest.json').read_bytes())['effective_source_inputs']
    candidate = json.loads((LANE.parent / 'composition-manifest.json').read_bytes())['files']
    files = {p.name: p for layer in (base, accepted, LANE) for p in layer.iterdir() if p.is_file()}
    payload = {}
    for name, transform in {'resource_core_budget.c': budget, 'vk_usnap.c': arena, 'vk_texture.c': texture,
                            'vk_texture_allocation.h': texture_failure, 'vk_exec_probe.c': probe}.items():
        key = 'runtime/' + name
        original = files[name].read_bytes()
        checksum = candidate[key]['candidate'] if key in candidate else expected[key]
        assert sha256(original).hexdigest() == checksum, name
        payload[name] = transform(original.decode()).encode()
    payload['focused_reclaim_probe.inc'] = (HERE / 'native_probe.inc').read_bytes()
    out = HERE / 'fixture'
    (out / 'runtime').mkdir(parents=True, exist_ok=True)
    for name, data in payload.items():
        (out / 'runtime' / name).write_bytes(data)
    (out / 'manifest.json').write_text(json.dumps({name: sha256(data).hexdigest()
                                                  for name, data in payload.items()}, indent=2) + '\n')


if __name__ == '__main__':
    main()
