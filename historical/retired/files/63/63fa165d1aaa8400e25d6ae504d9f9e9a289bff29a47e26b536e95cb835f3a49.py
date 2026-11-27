"""Preserve the exact named-table view owner when publishing a descriptor set."""
import argparse
from hashlib import sha256
import json
from pathlib import Path


HERE = Path(__file__).resolve().parent


def replace(text, before, after):
    assert text.count(before) == 1, before
    return text.replace(before, after)


def table_header(text):
    text = replace(text, 'VkNativeImageHold *vk_texture_table_view_hold_native(VkTextureTableViewHold *);\n', '')
    return replace(text, '''// Transfers a captured physical-only view owner to a set already protected by the combined-set lease.
void vk_texture_publication_update_native(TextureImagePublication *, uint32_t entry, VkImage, VkNativeImageHold *);''',
        '''// The desired named projection owns the exact selected view while the descriptor set acquires its own use.
void vk_texture_publication_update_table(TextureImagePublication *, uint32_t entry, VkImage, const VkTextureTableViewHold *);''')


def view_hold(text):
    return replace(text, '''VkNativeImageHold *vk_texture_table_view_hold_native(VkTextureTableViewHold *held) {
    VkNativeImageHold *native = held ? held->native : NULL;
    vk_native_image_retain(native);
    return native;
}

''', '')


def table(text):
    text = replace(text, '''static VkNativeImageHold *named_table_hold(uint32_t entry) {
    return named_table.installed ? vk_texture_table_view_hold_native(named_table.holds[entry]) : NULL;
}''', '''static int named_table_view(uint32_t entry, const VkTextureTableViewHold **hold) {
    *hold = named_table.installed ? named_table.holds[entry] : NULL;
    return named_table.installed;
}''')
    return replace(text, '''            pool_set_image(k, cell->id, view->image, view->view);
            if (old) vk_texture_table_view_hold_release(old);''', '''            // The selected source can change custody while the Vulkan image and view stay equal.
            // Send that new use through the same descriptor history as a changed Vulkan view.
            if (old != named_table.holds[entry] && PL.image[entry] == view->image && PL.view[entry] == view->view)
                pool_write(k, cell->id, view->view, VK_NULL_HANDLE);
            else pool_set_image(k, cell->id, view->image, view->view);
            if (old) vk_texture_table_view_hold_release(old);''')


def draw(text):
    text = replace(text, 'static VkNativeImageHold *named_table_hold(uint32_t entry);',
        'static int named_table_view(uint32_t entry, const VkTextureTableViewHold **hold);')
    return replace(text, '''        vk_texture_publication_update_native(PL.publication[owner], entry, PL.image[entry], named_table_hold(entry));''',
        '''        const VkTextureTableViewHold *held;
        if (named_table_view(entry, &held))
            vk_texture_publication_update_table(PL.publication[owner], entry, PL.image[entry], held);
        else vk_texture_publication_update(PL.publication[owner], entry, PL.image[entry]);''')


def uses(text):
    text = replace(text, '''static void texture_publication_update_selected(TextureImagePublication *publication, uint32_t entry,
                                                 VkImage image, VkNativeImageHold *selected) {
    if (!publication || !publication->entry_limit || entry >= publication->entry_limit ||
        (selected && !vk_native_image_hold_matches(selected, image)))
        rt_fatal("vk: invalid indexed publication update");
    lock();
    TextureMaterialInstance *instance = image ? content_use_image_find(image) : NULL;''',
        '''static void texture_publication_update_selected(TextureImagePublication *publication, uint32_t entry,
                                                 VkImage image, const VkTextureTableViewHold *held) {
    if (!publication || !publication->entry_limit || entry >= publication->entry_limit ||
        (held && !vk_native_image_hold_matches(held->native, image)))
        rt_fatal("vk: invalid indexed publication update");
    lock();
    const TextureMaterialUse *captured = held && held->material ? &held->material->use : NULL;
    // A named descriptor already selected its source and typed view at its authored cut. A later live
    // image-map association can represent a different owner of the same image and cannot select this use.
    TextureMaterialInstance *instance = captured ? captured->instance : NULL;
    if (!held && image) instance = content_use_image_find(image);''')
    text = replace(text, '''    VkNativeImageHold *native = selected;
    if (instance || (native && old.native && old.image == image)) {
        if (native) vk_native_image_release(native);
        native = NULL;
    }
    if (!instance && !native && old.native && old.image == image) native = old.native;''',
        '''    VkNativeImageHold *native = held && !captured ? held->native : NULL;
    if (!held && !instance && old.native && old.image == image) native = old.native;
    if (native != old.native) vk_native_image_retain(native);''')
    text = replace(text, '''            replacement = texture_use_insert(&publication->head, publication->buckets, instance, NULL);''',
        '''            replacement = texture_use_insert(&publication->head, publication->buckets, instance, captured);''')
    return replace(text, '''void vk_texture_publication_update_native(TextureImagePublication *publication, uint32_t entry, VkImage image,
                                           VkNativeImageHold *selected) {
    texture_publication_update_selected(publication, entry, image, selected);
}''', '''void vk_texture_publication_update_table(TextureImagePublication *publication, uint32_t entry, VkImage image,
                                          const VkTextureTableViewHold *held) {
    if (!!image != !!held) rt_fatal("vk: named descriptor publication lost its selected view owner");
    texture_publication_update_selected(publication, entry, image, held);
}''')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('parent_runtime', type=Path)
    parser.add_argument('--output', type=Path, default=HERE / 'held-publication')
    args = parser.parse_args()
    runtime = args.output / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    edits = {'vk_texture_table.h': table_header, 'texture_table_view_hold.inc': view_hold,
             'texture_table_draw.inc': table, 'vk_exec_draw.c': draw, 'vk_texture_uses.h': uses}
    files = {}
    for filename, edit in edits.items():
        before = (args.parent_runtime / filename).read_bytes()
        after = edit(before.decode('utf-8')).encode('utf-8')
        (runtime / filename).write_bytes(after)
        files[f'runtime/{filename}'] = {'parent': sha256(before).hexdigest(), 'candidate': sha256(after).hexdigest()}
    (args.output / 'composition-manifest.json').write_text(json.dumps({'files': files,
        'rebuild_units': ['vk_exec_draw.c', 'vk_texture.c']}, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
