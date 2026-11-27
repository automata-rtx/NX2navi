from pathlib import Path
import difflib
import hashlib
import json
import shutil

base = Path(__file__).resolve().parent
root = Path(json.loads((base / "live-capture.json").read_text())["build_files"])
out = base.parent / "diagnostic-next7-current-alias-attribution"
out.mkdir(exist_ok=True)
assert not list(out.iterdir())
before = {}
after = {}


def load(filename):
    name = "runtime/" + filename
    raw = (root / name).read_bytes()
    before[name] = raw
    assert b"\r\n" not in raw, filename
    return raw.decode()


def change(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def edit(text, begin, end, edits):
    start = text.index(begin)
    stop = text.index(end, start)
    part = text[start:stop]
    for old, new in edits:
        part = change(part, old, new)
    return text[:start] + part + text[stop:]


def save(filename, text):
    after["runtime/" + filename] = text.encode()


flag = """static int alias_probe_trace(void) {
    const char *flag = cfg_get("NX2NAVI_PROBE_CURRENT_IMAGE_ALIAS");
    return flag && !strcmp(flag, "1");
}

"""

text = load("vk_exec.c")
mark = "static VkExecRestoreResult prepare_alias_texture_read("
text = change(text, mark, flag + mark)
text = edit(text, mark, "static VkExecDispatchResult prepare_dispatch_inputs(", [
    (
        """    if (ex->tonemap_extent.width || ex->bc_written_mask || vk_contact_pending() ||
        !rc_registry_provisional_read_current(rc_registry_runtime(), vk_exec_resource_position()) ||
        !vk_exec_restore_copy_current(op, copy)) return VK_EXEC_RESTORE_STALE;""",
        """    const int temporal = ex->tonemap_extent.width || ex->bc_written_mask || vk_contact_pending();
    const int prefix = !temporal && rc_registry_provisional_read_current(
        rc_registry_runtime(), vk_exec_resource_position());
    const int current = prefix && vk_exec_restore_copy_current(op, copy);
    if (alias_probe_trace()) rt_log("vk: alias preparation scene %llu op %llu prior effects %d prefix %d source %d",
        (unsigned long long)ex->fence, (unsigned long long)ex->resource_op, temporal, prefix, current);
    if (!current) return VK_EXEC_RESTORE_STALE;""",
    ), (
        "    if (allocated != VK_SUCCESS) {",
        """    if (alias_probe_trace()) rt_log("vk: alias preparation allocation %d", allocated);
    if (allocated != VK_SUCCESS) {""",
    ), (
        "    if (!vk_exec_restore_copy_current(op, copy)) return VK_EXEC_RESTORE_STALE;",
        """    if (!vk_exec_restore_copy_current(op, copy)) {
        if (alias_probe_trace()) rt_log("vk: alias receipt changed closing its render pass");
        return VK_EXEC_RESTORE_STALE;
    }""",
    ), (
        "    VkSyncProgressResult progress = vk_exec_graphics_pool_progress(ex, 0);",
        """    VkSyncProgressResult progress = vk_exec_graphics_pool_progress(ex, 0);
    if (alias_probe_trace()) rt_log("vk: alias source readback prefix progress %d", progress);""",
    ), (
        """    if (progress != VK_SYNC_PROGRESS_COMPLETE || !vk_exec_restore_copy_current(op, copy))
        return VK_EXEC_RESTORE_STALE;""",
        """    if (progress != VK_SYNC_PROGRESS_COMPLETE || !vk_exec_restore_copy_current(op, copy)) {
        if (alias_probe_trace()) rt_log("vk: alias prefix insufficient or receipt changed after physical completion");
        return VK_EXEC_RESTORE_STALE;
    }""",
    ), (
        "    if (!copy->image) return VK_EXEC_RESTORE_STALE;",
        """    if (!copy->image) {
        if (alias_probe_trace()) rt_log("vk: alias receiver upload rejected after source readback");
        return VK_EXEC_RESTORE_STALE;
    }""",
    ), (
        "    int captured = vk_exec_restore_copy_capture(ex, op, copy);",
        """    int captured = vk_exec_restore_copy_capture(ex, op, copy);
    if (alias_probe_trace()) rt_log("vk: alias T2B capture scene %llu op %llu destination %#llx serial %llu result %d compose %d",
        (unsigned long long)ex->fence, (unsigned long long)ex->resource_op, (unsigned long long)op->src,
        (unsigned long long)op->tex->serial, captured, copy->alias != NULL);""",
    )
])
save("vk_exec.c", text)

text = load("vk_exec_xfer.c")
mark = "int vk_exec_restore_copy_capture("
text = change(text, mark, flag + mark)
text = edit(text, mark, "void vk_exec_restore_copy_commit(", [
    (
        "        if (captured <= 0) return captured;",
        """        if (alias_probe_trace()) rt_log("vk: alias native capture result %d", captured);
        if (captured <= 0) return captured;""",
    ), (
        """    if (shape.scale <= 1 && sub_region(op->tex, &op->view, op->has_view, &op->r, 1, &source) &&
        buffer_side(ex, &source, op->src, &copy->size, &layout, &destination, 1) && destination.pool &&
        mem_backing_capture(op->src, copy->size, &copy->destination) == RC_BACKING_OK &&
        vk_exec_restore_copy_current(op, copy)) return 1;""",
        """    int region = shape.scale <= 1 && sub_region(op->tex, &op->view, op->has_view, &op->r, 1, &source);
    int dst = region && buffer_side(ex, &source, op->src, &copy->size, &layout, &destination, 1) && destination.pool;
    int mapping = dst && mem_backing_capture(op->src, copy->size, &copy->destination) == RC_BACKING_OK;
    int current = mapping && vk_exec_restore_copy_current(op, copy);
    if (alias_probe_trace()) rt_log("vk: alias transfer region %d destination %d mapping %d current %d bytes %#llx",
        region, dst, mapping, current, (unsigned long long)copy->size);
    if (current) return 1;""",
    ), (
        """    return vk_mem_canonical_source_qualify(copy->destination, op->src, copy->size) == RC_REGISTRY_OK &&
        (!copy->alias || vk_texture_alias_read_current(copy->alias));""",
        """    RcRegistryResult qualified = vk_mem_canonical_source_qualify(copy->destination, op->src, copy->size);
    int current = qualified == RC_REGISTRY_OK && (!copy->alias || vk_texture_alias_read_current(copy->alias));
    if (alias_probe_trace()) rt_log("vk: alias transfer destination result %d qualified receipt %d", qualified, current);
    return current;""",
    )
])
save("vk_exec_xfer.c", text)

text = load("vk_texture.c")
mark = "static int image_alias_note_written("
text = change(text, mark, flag + mark)
text = edit(text, mark, "static int image_alias_guest_mapping_current(", [
    (
        """    if (!image_alias_material_layout(e, &layout) || !e->image_private_mapping_count ||
        e->image_private_mapping_count != e->image_mapped_hold_count) return 0;""",
        """    int shape = image_alias_material_layout(e, &layout);
    if (alias_probe_trace()) rt_log("vk: alias writer serial %llu image %p output %llu/%llu shape %d private %u holds %u",
        (unsigned long long)e->t.serial, (void *)e->pub.image, (unsigned long long)output.scene,
        (unsigned long long)output.ordinal, shape, e->image_private_mapping_count, e->image_mapped_hold_count);
    if (!shape || !e->image_private_mapping_count ||
        e->image_private_mapping_count != e->image_mapped_hold_count) return 0;""",
    ), (
        """    if (total != count || !groups) goto done;
    result = rc_registry_native_image_write_fragments(rc_registry_runtime(), (uint64_t)(uintptr_t)e->pub.image,
                                                       writes, groups, output) == RC_REGISTRY_OK;""",
        """    if (alias_probe_trace()) rt_log("vk: alias writer projection covered %u grouped %u backing owners %u", count, total, groups);
    if (total != count || !groups) goto done;
    RcRegistryResult written = rc_registry_native_image_write_fragments(rc_registry_runtime(),
        (uint64_t)(uintptr_t)e->pub.image, writes, groups, output);
    if (alias_probe_trace()) {
        const RcRegistryNativeImageWrite *w = &writes[0];
        rt_log("vk: alias writer registry result %d first hold %llu/%u mapping %llu backing %llu:%#llx+%#llx",
            written, (unsigned long long)w->owner.hold.id, w->owner.hold.index,
            (unsigned long long)w->owner.interval.mapping, (unsigned long long)w->owner.interval.range.backing,
            (unsigned long long)w->owner.interval.range.offset, (unsigned long long)w->owner.interval.range.size);
    }
    result = written == RC_REGISTRY_OK;""",
    ), (
        """    if (e && e->t.serial == t->serial && e->pub.image == image)
        image_alias_note_written(e, output);""",
        """    if (e && e->t.serial == t->serial && e->pub.image == image) {
        int noted = image_alias_note_written(e, output);
        if (alias_probe_trace()) rt_log("vk: alias actual B2T writer projected %d", noted);
    } else if (alias_probe_trace()) {
        rt_log("vk: alias actual B2T writer could not resolve requested serial %llu native image %p",
            (unsigned long long)t->serial, (void *)image);
    }""",
    )
])
text = edit(text, "static int image_alias_capture_sources(", "VkResult vk_texture_alias_read_allocate(", [
    (
        "            if (!image_alias_source_current(e) || !image_alias_material_layout(e, &source->layout)) return 0;",
        """            int actual = image_alias_source_current(e);
            int layout = actual && image_alias_material_layout(e, &source->layout);
            if (alias_probe_trace())
                rt_log("vk: alias named producer %p current %d layout %d output %llu/%llu hold %llu/%u",
                    (void *)image, actual, layout, (unsigned long long)f->output.scene,
                    (unsigned long long)f->output.ordinal, (unsigned long long)f->binding.hold.id, f->binding.hold.index);
            if (!layout) return 0;""",
    ), (
        "    if (!e || e->t.serial != t->serial || !e->alias_fragment_owner) { unlock(); return 0; }",
        """    if (alias_probe_trace()) rt_log("vk: alias receiver serial %llu read %llu/%llu image %p eligible owner %d",
        (unsigned long long)t->serial, (unsigned long long)read.scene, (unsigned long long)read.ordinal,
        e ? (void *)e->pub.image : NULL, e && e->alias_fragment_owner);
    if (!e || e->t.serial != t->serial || !e->alias_fragment_owner) { unlock(); return 0; }""",
    ), (
        """        current = texture_alias_demand(&t->d, &alias->receiver_layout, alias->receiver_mapping, alias->mapping_count,
            alias->result.addr, alias->guest_bytes, alias->demands, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->demand_count) &&
            rc_registry_native_image_fragments(rc_registry_runtime(), alias->demands, alias->demand_count, read,
                alias->fragments, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->fragment_count) == RC_REGISTRY_OK;""",
        """        int demanded = texture_alias_demand(&t->d, &alias->receiver_layout, alias->receiver_mapping, alias->mapping_count,
            alias->result.addr, alias->guest_bytes, alias->demands, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->demand_count);
        RcRegistryResult result = demanded ? rc_registry_native_image_fragments(rc_registry_runtime(), alias->demands,
            alias->demand_count, read, alias->fragments, IMAGE_ALIAS_MAX_WRITE_FRAGMENTS, &alias->fragment_count) :
            RC_REGISTRY_INVALID;
        if (alias_probe_trace()) {
            rt_log("vk: alias receiver demand %d extent count %u fragment registry result %d fragments %u",
                demanded, alias->demand_count, result, alias->fragment_count);
            if (result != RC_REGISTRY_OK && alias->demand_count) {
                RcRegistryReadBlocker blocker;
                RcSourceRange range = alias->demands[0].range;
                if (rc_registry_diagnose_read_blocker(rc_registry_runtime(), range, read, &blocker))
                    rt_log("vk: alias receiver first-range guard %u reason %d producer %llu/%llu image %#llx",
                        blocker.guard_reason, blocker.reason, (unsigned long long)blocker.sample.position.scene,
                        (unsigned long long)blocker.sample.position.ordinal, (unsigned long long)blocker.sample.writer_image);
            }
        }
        current = result == RC_REGISTRY_OK;""",
    ), (
        "    if (current && reconstruct) current = image_alias_capture_sources(alias);",
        """    if (current && reconstruct) current = image_alias_capture_sources(alias);
    if (alias_probe_trace()) rt_log("vk: alias receiver current %d reconstruct %d actual producers %u",
        current, reconstruct, alias->source_count);""",
    ), (
        "    if (rc_registry_position_compare(alias->read, vk_exec_resource_position())) return 0;",
        """    if (rc_registry_position_compare(alias->read, vk_exec_resource_position())) {
        if (alias_probe_trace()) rt_log("vk: alias receiver read position moved");
        return 0;
    }""",
    ), (
        "    unlock();\n    return exact;",
        """    unlock();
    if (alias_probe_trace()) rt_log("vk: alias retained sources current %d expected %u returned %u",
        exact, alias->fragment_count, received);
    return exact;""",
    )
])
save("vk_texture.c", text)


def sha(data):
    return hashlib.sha256(data).hexdigest()


check = json.loads((base / "checkpoint-verification.json").read_text())
assert check["exe_sha256"].startswith("cea1a8ca")
assert check["archive_sha256"].startswith("5caf330e")
sources = {}
review = b""
for name, data in before.items():
    payload = out / "archive-overlay" / name
    payload.parent.mkdir(parents=True, exist_ok=True)
    payload.write_bytes(after[name])
    review += "".join(difflib.unified_diff(
        data.decode().splitlines(keepends=True), after[name].decode().splitlines(keepends=True),
        fromfile=f"a/{name}", tofile=f"b/{name}")).encode()
    sources[name] = dict(original=sha(data), result=sha(after[name]), payload=str(payload))
for name in ("run_correctness.py", "fg_companion.py", "run_probe.py", "resource-path-game-stage.json"):
    shutil.copyfile(base / name, out / name)
(out / "reviewed.patch").write_bytes(review)
spec = dict(label="Native current image alias producer and request qualification diagnostics",
    chain=[dict(directory=base.name, exe_sha256=check["exe_sha256"], archive_sha256=check["archive_sha256"])],
    files=sources, recompile=list(sources), patch="reviewed.patch", patch_sha256=sha(review), private_artifacts=True)
(out / "diagnostic.json").write_text(json.dumps(spec, indent=2) + "\n")
print(spec["patch_sha256"])
