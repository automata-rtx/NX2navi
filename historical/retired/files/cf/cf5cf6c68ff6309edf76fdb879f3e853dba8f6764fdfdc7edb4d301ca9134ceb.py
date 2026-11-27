"""Compose the original native mesh-argument projection on a verified source tree."""
import argparse
import hashlib
import json
from pathlib import Path

HERE = Path(__file__).resolve().parent


def once(text, old, new):
    assert text.count(old) == 1, old
    return text.replace(old, new)


def draw_source(text):
    text = once(text, "} ScratchUse;\n", '} ScratchUse;\n#include "mesh_arg_types.inc"\n')
    text = once(text, "    int nchunks, cchunks;\n", "    int nchunks, cchunks;\n    Chunk *mesh_pages;\n    int nmesh_pages, cmesh_pages;\n")
    text = once(text, "    uint32_t ma_brk;", "    MeshAheadPlan mesh_ahead_plan;\n    uint32_t ma_brk;")
    text = once(text, "    for (int i = 0; i < r->nchunks; i++) scratch_release(r->chunks[i].use);",
        "    for (int i = 0; i < r->nchunks; i++) scratch_release(r->chunks[i].use);\n"
        "    for (int i = 0; i < r->nmesh_pages; i++) scratch_release(r->mesh_pages[i].use);\n"
        "    free(r->mesh_pages);\n    r->mesh_pages = NULL; r->nmesh_pages = 0;")
    text = once(text, "    int keep = use->size == CHUNK_BYTES && nspare_chunk < SPARE_CHUNKS;",
        "    int keep = use->size == (use->map ? CHUNK_BYTES : MESH_ARGUMENT_PAGE_BYTES) && nspare_chunk < SPARE_CHUNKS;")
    text = once(text, "static int scratch_spare_ready(void *context) {", """static int scratch_spare_take(Chunk *out, int mapped) {
    int found = 0;
    plat_mutex_lock(&spare_lock);
    for (int i = nspare_chunk - 1; i >= 0; --i) {
        if (!!spare_chunk[i].map != mapped) continue;
        *out = spare_chunk[i];
        spare_chunk[i] = spare_chunk[--nspare_chunk];
        found = 1;
        break;
    }
    plat_mutex_unlock(&spare_lock);
    return found;
}
static int scratch_spare_ready(void *context) {""")
    text = once(text, "    int ready = nspare_chunk && request <= CHUNK_BYTES;",
        "    int ready = 0;\n    if (request <= CHUNK_BYTES)\n"
        "        for (int i = 0; i < nspare_chunk && !ready; ++i) ready = spare_chunk[i].map != NULL;")
    text = once(text, "uint64_t requested, const RcVmaDependency *dependency)",
        "uint64_t requested, int mapped, const RcVmaDependency *dependency)")
    text = once(text, "((requested <= CHUNK_BYTES && use->size == CHUNK_BYTES) ||",
        "((!!use->map == mapped && use->size == (mapped ? CHUNK_BYTES : MESH_ARGUMENT_PAGE_BYTES) &&\n"
        "              requested <= use->size) ||")
    text = once(text, "scratch_prior(ex->fence, size, &dependency)", "scratch_prior(ex->fence, size, 1, &dependency)")
    text = once(text, """        int reused = 0;
        if (n == CHUNK_BYTES) {
            plat_mutex_lock(&spare_lock);
            if (nspare_chunk) { *c = spare_chunk[--nspare_chunk]; reused = 1; }
            plat_mutex_unlock(&spare_lock);
        }
        if (!reused) {""", "        if (n != CHUNK_BYTES || !scratch_spare_take(c, 1)) {")
    start = text.index("struct EffectDeclaration {")
    text = text[:start] + once(text[start:], "    VkDescriptorBufferInfo indices;", "    MeshArgumentRead *mesh_argument;\n    VkDescriptorBufferInfo indices;")
    text = once(text, "// DrawMeshTasksIndirect: one draw from its ring entry", """static int mesh_argument_trace(int ahead) {
    static int enabled;
    int current = __atomic_load_n(&enabled, __ATOMIC_RELAXED);
    if (!current) {
        current = rt_knob("MESH_ARG_TRACE", "0") ? 2 : 1;
        __atomic_store_n(&enabled, current, __ATOMIC_RELAXED);
    }
    static unsigned hits[2][2];
    return current == 2 && __atomic_fetch_add(&hits[frame_step_world_us() >= 0][ahead], 1, __ATOMIC_RELAXED) < 16;
}

#include "mesh_argument_draw.inc"

// DrawMeshTasksIndirect: one draw from its ring entry""")
    start = text.index("static void op_draw_mesh_ind(")
    end = text.index("static void bind_index(", start)
    block = text[start:end]
    block = once(block, """    VkMemSpan ip;
    if (!vk_mem_resolve(d->ind, 12, &ip) || ip.offset % 4)
        return warn_once(W_INDIRECT, "indirect mesh draw arguments at %#llx are not backed or not aligned: skipped",
                         (unsigned long long)d->ind);
    ex->dc->c0_binst = 0;
    VK_MEM_USE(ip);""", """    MeshArgumentRead *argument = fallback ? NULL : mesh_argument_original(ex, d);
    if (vk_device_is_lost()) return;
    VkMemSpan ip;
    if (argument) ip = argument->selected;
    else {
        if (!vk_mem_resolve(d->ind, 12, &ip) || ip.offset % 4)
            return warn_once(W_INDIRECT, "indirect mesh draw arguments at %#llx are not backed or not aligned: skipped",
                             (unsigned long long)d->ind);
        VK_MEM_USE(ip);
    }
    ex->dc->c0_binst = 0;""")
    block = once(block,
        '    if (!mesh_ring_entry(ex, d, &ip, &at)) return warn_once(W_MESH, "the indirect mesh ring could not be created: skipped");',
        '    if (argument) at = argument->argument.offset;\n'
        '    else if (!mesh_ring_entry(ex, d, &ip, &at)) return warn_once(W_MESH, "the indirect mesh ring could not be created: skipped");')
    block = once(block, "    rec_draw_mesh_ind(fn, ex->cb, mesh_ring, at, 1, 12);",
        "    rec_draw_mesh_ind(fn, ex->cb, argument ? argument->argument.page->buffer : mesh_ring, at, 1, 12);\n"
        "    if (argument) mesh_argument_issued(ex, argument);")
    text = text[:start] + block + text[end:]
    text = once(text, "    uint64_t sp = (uint64_t)nspare_pool, sc = (uint64_t)nspare_chunk;",
        "    uint64_t sp = (uint64_t)nspare_pool, sc = (uint64_t)nspare_chunk, scratch_bytes = 0;\n"
        "    for (int i = 0; i < nspare_chunk; ++i) scratch_bytes += spare_chunk[i].size;")
    text = once(text, "SPARE_CHUNKS, sc * CHUNK_BYTES);", "SPARE_CHUNKS, scratch_bytes);")
    return once(text, "    resolved_inputs_release(d);", "    resolved_inputs_release(d);\n    mesh_argument_drop(d->mesh_argument);")


def digest(raw):
    return hashlib.sha256(raw).hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("parent_runtime", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--normal", action="store_true")
    args = parser.parse_args()
    runtime = args.output / "runtime"
    runtime.mkdir(parents=True, exist_ok=True)
    files = {}
    changes = {
        "vk_exec_draw.c": draw_source,
        "vk_native_effect_history.inc": lambda s: s + (HERE / "mesh_effect_window.inc").read_text(encoding="utf-8"),
        "vk_native_effects.h": lambda s: s + "\n// Remove candidate backing ranges touched between two original reads in the same recorder.\n"
            "uint64_t vk_native_effect_buffer_window(RcRegistryPosition, RcRegistryPosition, uint64_t topology,\n"
            "    const RcSourceRange *ranges, uint64_t candidates);\n",
    }
    for name, transform in changes.items():
        parent = (args.parent_runtime / name).read_bytes()
        changed = transform(parent.decode()).replace("\r\n", "\n").encode()
        (runtime / name).write_bytes(changed)
        files[f"runtime/{name}"] = {"parent": digest(parent), "candidate": digest(changed)}
    for name in ("mesh_arg_types.inc", "mesh_argument_draw.inc"):
        payload = (HERE / name).read_bytes()
        if args.normal and name == "mesh_argument_draw.inc":
            text = payload.decode()
            text = once(text, '"resource-core mesh-argument issued scene=%llu',
                        '"resource-core mesh-argument issued world=%d program=%llu scene=%llu')
            text = once(text, "            (unsigned long long)read->input.at.scene,",
                "            frame_step_world_us() >= 0, (unsigned long long)read->input.program,\n"
                "            (unsigned long long)read->input.at.scene,")
            payload = text.encode()
        (runtime / name).write_bytes(payload)
        files[f"runtime/{name}"] = {"candidate": digest(payload)}
    manifest = {"files": files, "rebuild_units": ["vk_memory.c", "vk_exec_draw.c", "vk_exec.c", "vk_texture.c",
                                                  "vk_exec_xfer.c", "vk_dlaa.c", "vk_contact.c"]}
    (args.output / "composition-manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
    if args.normal:
        base = args.parent_runtime.parents[1]
        receipt = json.loads((base / "verified-build.json").read_bytes())
        inputs = (base / "input-manifest.json").read_bytes()
        assert digest(inputs) == receipt["input_manifest_sha256"]
        expected = json.loads(inputs)["effective_source_inputs"]
        assert all(expected.get(name) == value.get("parent") for name, value in files.items())
        normal = {"parent_exe_sha256": receipt["sha256"], "layout_changes": False,
                  "files": {name: {"sha256": value["candidate"]} for name, value in files.items()}}
        (args.output / "normal-manifest.json").write_text(json.dumps(normal, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    main()
