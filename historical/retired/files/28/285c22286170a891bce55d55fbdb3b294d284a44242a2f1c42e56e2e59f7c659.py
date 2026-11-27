"""Stage the offscreen named-material handoff test on an exact renderer."""
from pathlib import Path
from runpy import run_path


HERE = Path(__file__).resolve().parent
BUILD = HERE.parent
TEMPLATE = BUILD / 'resource-core-hybrid-converted-arrays/focused-native/stage.py'
SHADER = BUILD / 'native-bindless-ordered-overlay/runtime/pool_restore_probe_spv.h'


def probe_program():
    source = (HERE / 'probe.inc').read_text(encoding='utf-8')
    enum_end = source.index('\n', source.index('enum { NAMED_LEFT'))
    helpers_start = source.index('static void named_register(')
    helpers_end = source.index('static int focused_cpu_sample_probe(')
    return source[:enum_end] + '\n\n' + source[helpers_start:helpers_end] + (HERE / 'held_probe.inc').read_text(encoding='utf-8')


def main():
    text = TEMPLATE.read_text(encoding='utf-8')
    scope = {'__file__': str(TEMPLATE), '__name__': 'named_held_fixture'}
    exec(compile(text, str(TEMPLATE), 'exec'), scope)
    rep, read = scope['replace_once'], scope['loads']

    def loads(data):
        result = read(data)
        if 'files' in result and 'rebuild_units' in result:
            for record in result['files'].values():
                record.setdefault('parent', None)
        return result

    scope['loads'] = loads
    marker = run_path(str(BUILD.parent / 'tools/check_content.py'))['GENERATED_MARKER']
    scope['shaders'] = lambda: f'// {marker}\n' + SHADER.read_text(encoding='utf-8')
    scope['probe_program'] = probe_program
    text = rep(text, 'assert pins["parent"] == manifest["effective_source_inputs"][name]',
        'assert pins["parent"] == manifest["effective_source_inputs"].get(name)')
    hooks = '''    name = "runtime/vk_exec_draw.c"
    payload[name] = replace_once(get(name), "    plat_mutex_lock(&pool_mt);\\n    named_marks_collect();\\n    named_table_compare(&named);",
        "    extern void focused_named_before_install(uint32_t, uint64_t, VkImage, VkImageView, const VkTextureTableViewHold *);\\n"
        "    if (named.cut && (named.kinds & 4)) for (uint32_t i = 0; i < named.count; i++) {\\n"
        "        TextureTableCell *cell = &named.cells[i];\\n"
        "        TextureTableView *selected = &cell->views[2];\\n"
        "        focused_named_before_install(cell->id, cell->registration, selected->image, selected->view, selected->hold);\\n"
        "    }\\n    plat_mutex_lock(&pool_mt);\\n    named_marks_collect();\\n    named_table_compare(&named);").encode()
    payload[name] += b"\\nunsigned focused_named_set_users(unsigned index) {\\n"
    payload[name] += b"    return __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE);\\n}\\n"
    name = "runtime/texture_table_draw.inc"
    draw_source = replace_once(get(name),
        "    int status = vk_texture_table_sample_locked(cut, cell->id, creation_deadline, refused_registration, &sample);",
        "    extern uint64_t focused_named_snapshot_refusals(void);\\n"
        "    extern void focused_named_source(unsigned, uint64_t, unsigned);\\n"
        "    uint64_t refused_before = focused_named_snapshot_refusals();\\n"
        "    int status = vk_texture_table_sample_locked(cut, cell->id, creation_deadline, refused_registration, &sample);\\n"
        "    focused_named_source(cell->id, focused_named_snapshot_refusals() - refused_before, sample.ordinary);")
    payload[name] = replace_once(draw_source, "    if (!issue.live || !issue.native_views) return;",
        "    if (!issue.live || !issue.native_views) return;\\n"
        "    extern uint64_t focused_named_actual_material(const TextureImagePublication *, uint32_t, uint64_t *);\\n"
        "    extern void focused_named_bound(uint64_t, uint64_t, unsigned, VkImage, VkImageView, uint64_t, uint64_t);\\n"
        "    const uint32_t member = VK_POOL_TEX * 2 + 18;\\n"
        "    uint64_t native = 0;\\n"
        "    const uint64_t material = focused_named_actual_material(PL.publication[issue.index], member, &native);\\n"
        "    focused_named_bound(position.scene, issue.part, issue.index, PL.image[member], PL.view[member],\\n"
        "                        material, native);").encode()
    name = "runtime/vk_texture_uses.h"
    payload[name] = replace_once(get(name), "            replacement = texture_use_insert(&publication->head, publication->buckets, instance, captured);",
        "            extern void focused_named_material_fork(uint32_t, VkImage, uint64_t);\\n"
        "            focused_named_material_fork(entry, image, captured ? captured->instance->value.id : 0);\\n"
        "            replacement = texture_use_insert(&publication->head, publication->buckets, instance, captured);").encode()
    name = "runtime/vk_texture.c"
    payload[name] += b"\\nuint64_t focused_named_snapshot_refusals(void) { return material_stats.snapshot_refused; }\\n"
    payload[name] += b"\\nuint64_t focused_named_held_material(const VkTextureTableViewHold *held, uint64_t *native) {\\n"
    payload[name] += b"    *native = held ? (uintptr_t)held->native : 0;\\n"
    payload[name] += b"    return held && held->material ? held->material->use.instance->value.id : 0;\\n}\\n"
    payload[name] += b"\\nuint64_t focused_named_actual_material(const TextureImagePublication *p, uint32_t member, uint64_t *native) {\\n"
    payload[name] += b"    if (!p || !p->entry_capacity) return 0;\\n"
    payload[name] += b"    const TexturePublicationEntry *cell = &p->entries[texture_publication_entry_at(p, member)];\\n"
    payload[name] += b"    *native = (uintptr_t)cell->native;\\n"
    payload[name] += b"    return cell->use ? cell->use->use.instance->value.id : 0;\\n}\\n"
    roots = []'''
    text = rep(text, '    roots = []', hooks)
    body = text[text.index('def main():'):text.index('if __name__ == "__main__":')]
    exec(compile(body, str(TEMPLATE), 'exec'), scope)
    scope['main']()


if __name__ == '__main__':
    main()
