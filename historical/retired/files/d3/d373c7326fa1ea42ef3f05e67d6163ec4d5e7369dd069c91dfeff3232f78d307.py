"""Stage the named-table allocation-pressure fixture on an exact renderer."""
from pathlib import Path
from runpy import run_path


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
TEMPLATE = BUILD / 'resource-core-hybrid-converted-arrays/focused-native/stage.py'
SHADER = BUILD / 'native-bindless-ordered-overlay/runtime/pool_restore_probe_spv.h'


def main():
    text = TEMPLATE.read_text(encoding='utf-8')
    scope = {'__file__': str(TEMPLATE), '__name__': 'named_capacity_fixture'}
    exec(compile(text, str(TEMPLATE), 'exec'), scope)
    rep, reads = scope['replace_once'], scope['loads']

    def loads(data):
        result = reads(data)
        if 'files' in result and 'rebuild_units' in result:
            for record in result['files'].values():
                record.setdefault('parent', None)
        return result

    scope['loads'] = loads
    scope['UNITS'] = (*scope['UNITS'], 'resource_core_budget.c')
    marker = run_path(str(BUILD.parent / 'tools/check_content.py'))['GENERATED_MARKER']
    scope['shaders'] = lambda: f'// {marker}\n' + SHADER.read_text(encoding='utf-8')
    scope['probe_program'] = lambda: (HERE / 'probe.inc').read_text(encoding='utf-8')
    text = rep(text, 'assert pins["parent"] == manifest["effective_source_inputs"][name]',
        'assert pins["parent"] == manifest["effective_source_inputs"].get(name)')
    hooks = '''    name = "runtime/resource_core_budget.c"
    payload[name] = replace_once(get(name), "    // No VK_EXT_memory_budget is an unknown GPU allowance,",
        "    extern void focused_named_sample_limit(RcBudgetSample *);\\n"
        "    focused_named_sample_limit(out);\\n"
        "    // No VK_EXT_memory_budget is an unknown GPU allowance,").encode()
    payload[name] += b"\\nvoid focused_named_force_refresh(void) {\\n"
    payload[name] += b"    budget_lock();\\n    init_locked();\\n    sample_locked(2);\\n    budget_unlock();\\n}\\n"
    name = "runtime/vk_texture_allocation.h"
    payload[name] = replace_once(get(name),
        "    VkResult result = resource_core_vma_create_image(&request, c->vma, image, allocation, out, memory, NULL, &admission);",
        "    VmaAllocationCreateInfo fixture = *allocation;\\n"
        "    extern int focused_named_dedicated(void);\\n"
        "    if (named_texture_work && focused_named_dedicated() && !fixture.pool) {\\n"
        "        fixture.flags |= VMA_ALLOCATION_CREATE_DEDICATED_MEMORY_BIT;\\n"
        "        fixture.requiredFlags |= VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT;\\n"
        "    }\\n"
        "    VkResult result = resource_core_vma_create_image(&request, c->vma, image, &fixture, out, memory, NULL, &admission);").encode()
    name = "runtime/vk_texture.c"
    payload[name] = replace_once(get(name), "    if (!img && tex_mirrored(t) && samples == 1) {",
        "    extern int focused_named_dedicated(void);\\n"
        "    if (!img && tex_mirrored(t) && samples == 1 && !(named_texture_work && focused_named_dedicated())) {").encode()
    name = "runtime/texture_table_draw.inc"
    payload[name] = replace_once(get(name), "    static unsigned reports[VK_TEXTURE_TABLE_CAPACITY + 1];",
        "    extern void focused_named_outcome(uint32_t, const VkTextureTableSample *, uint8_t, int);\\n"
        "    focused_named_outcome(cell->id, sample, reason, kind);\\n"
        "    static unsigned reports[VK_TEXTURE_TABLE_CAPACITY + 1];").encode()
    name = "runtime/vk_exec_draw.c"
    payload[name] += b"\\nVkImage focused_named_member(uint32_t cell, VkImageView *view) {\\n"
    payload[name] += b"    size_t entry = 2 * VK_POOL_TEX + cell;\\n    *view = PL.view[entry];\\n    return PL.image[entry];\\n}\\n"
    roots = []'''
    text = rep(text, '    roots = []', hooks)
    body = text[text.index('def main():'):text.index('if __name__ == "__main__":')]
    exec(compile(body, str(TEMPLATE), 'exec'), scope)
    scope['main']()


if __name__ == '__main__':
    main()
