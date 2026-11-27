"""Apply the named table install change over a frozen replay candidate."""

from pathlib import Path
import sys


def substitute(data, old, new):
    if data.count(old) != 1:
        raise ValueError("named table install source anchor changed")
    return data.replace(old, new)


def update(path, fn):
    source = path.read_bytes()
    changed = fn(source.decode("utf-8").replace("\r\n", "\n")).encode("utf-8")
    path.write_bytes(changed.replace(b"\n", b"\r\n") if b"\r\n" in source else changed)


def late_install(text):
    start = text.index("static void named_table_install(")
    end = text.index("static void named_table_bind(", start)
    install = text[start:end]
    if install.count("if (old) vk_texture_table_view_hold_release(old);") != 2:
        raise ValueError("unexpected release sites in named table install")
    install = install.replace("if (old) vk_texture_table_view_hold_release(old);",
                              "if (old) vk_texture_table_view_hold_release_locked(old);")
    install = substitute(install, """            VkTextureTableViewHold *old = named_table.holds[entry];
            named_table.holds[entry] = view->hold;
            view->hold = NULL;
            if (!r->full) named_table.native_by_kind[k] -= PL.image[entry] != VK_NULL_HANDLE;
            named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
            // The selected source can change custody while the Vulkan image and view stay equal.
            // Send that new use through the same descriptor history as a changed Vulkan view.
            if (old != named_table.holds[entry] && PL.image[entry] == view->image && PL.view[entry] == view->view)
                pool_write(k, cell->id, view->view, VK_NULL_HANDLE);
            else pool_set_image(k, cell->id, view->image, view->view);
            if (old) vk_texture_table_view_hold_release_locked(old);""", """            VkTextureTableViewHold *old = named_table.holds[entry];
            const int same_binding = PL.image[entry] == view->image && PL.view[entry] == view->view;
            if (same_binding && old == view->hold) {
                // Preserve the installed reference and drop the plan's duplicate under the lock above.
                if (r->full) named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
                if (old) vk_texture_table_view_hold_release_locked(old);
                view->hold = NULL;
                continue;
            }
            named_table.holds[entry] = view->hold;
            view->hold = NULL;
            if (!r->full) named_table.native_by_kind[k] -= PL.image[entry] != VK_NULL_HANDLE;
            named_table.native_by_kind[k] += view->image != VK_NULL_HANDLE;
            // The selected source can change custody while the Vulkan image and view stay equal.
            // Send that new use through the same descriptor history as a changed Vulkan view.
            if (same_binding) pool_write(k, cell->id, view->view, VK_NULL_HANDLE);
            else pool_set_image(k, cell->id, view->image, view->view);
            if (old) vk_texture_table_view_hold_release_locked(old);""")
    return text[:start] + install + text[end:]


def hold_release(text):
    text = substitute(text, """void vk_texture_table_view_hold_release(VkTextureTableViewHold *held) {
    if (!held) return;
    lock();
    if (!__atomic_sub_fetch""", """void vk_texture_table_view_hold_release_locked(VkTextureTableViewHold *held) {
    if (!held) return;
    if (!__atomic_sub_fetch""")
    return substitute(text, """    unlock();
}

int vk_texture_table_view_retired_locked""", """}

void vk_texture_table_view_hold_release(VkTextureTableViewHold *held) {
    if (!held) return;
    lock();
    vk_texture_table_view_hold_release_locked(held);
    unlock();
}

int vk_texture_table_view_retired_locked""")


def main(runtime):
    update(runtime / "texture_table_draw.inc", late_install)
    update(runtime / "texture_table_view_hold.inc", hold_release)
    update(runtime / "vk_texture_table.h", lambda text: substitute(text,
        "void vk_texture_table_view_hold_release(VkTextureTableViewHold *);",
        "void vk_texture_table_view_hold_release(VkTextureTableViewHold *);\n"
        "// The caller holds the texture lock across the selected view update.\n"
        "void vk_texture_table_view_hold_release_locked(VkTextureTableViewHold *);"))


if __name__ == "__main__":
    main(Path(sys.argv[1]))
