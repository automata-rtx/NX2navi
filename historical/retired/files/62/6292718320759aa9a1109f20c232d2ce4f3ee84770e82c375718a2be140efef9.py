"""Associate actual direct and indirect compute writes with their selected physical buffers."""
from argparse import ArgumentParser
from hashlib import sha256
import json
from pathlib import Path
from runpy import run_path
from zipfile import ZipFile


HERE = Path(__file__).resolve().parent
one = run_path(str(HERE / "compose_placed_lifecycle.py"))["edit"]


def writer(text):
    text = one(text, "               (unsigned long long)d->gpa_binding_part, d->opcode,",
        "               (unsigned long long)d->physical_writer_part, d->opcode,")
    text = one(text, '"opcode=%u program=%llu state=%s buffers=%u images=%u gpa_ranges=%u native_ranges=%u attached=%d",',
        '"opcode=%u program=%llu state=%s buffers=%u images=%u gpa_ranges=%u native_ranges=%u scratch=%u attached=%d",')
    text = one(text, "               reason, buffer_count, image_count, d->gpa_count, native_count, attached);",
        "               reason, buffer_count, image_count, d->gpa_count, native_count, d->physical_scratch_members, attached);")
    text = one(text, "    static unsigned reports[2][2];\n    const unsigned world = frame_step_world_us() >= 0;\n"
        "    if (__atomic_fetch_add(&reports[world][attached], 1, __ATOMIC_RELAXED) < 14)",
        "    static unsigned reports[2][3][2];\n    const unsigned world = frame_step_world_us() >= 0;\n"
        "    const unsigned family = d->gpa_count ? 2 : d->opcode == OP_DISPATCH_IND;\n"
        "    if (__atomic_fetch_add(&reports[world][family][attached], 1, __ATOMIC_RELAXED) < 12)")
    start = text.index("static void physical_writer_dispatch_issued(")
    end = text.index("    uint32_t buffers = 0, images = 0;", start)
    text = text[:start] + """static void physical_writer_dispatch_issued(VkExec *ex, const VkPipeInfo *info, const GfxShader *shader,
                                            int other_writes, const VkGpaNativeRange *scratch_write) {
    EffectDeclaration *d = effect_current;
    if (!d || !d->companion_writes || d->gpa_unknown ||
        (d->opcode != OP_DISPATCH && d->opcode != OP_DISPATCH_IND) ||
        d->fallback || d->physical_writes || !resource_effects_is_opaque(d->commands))
        return;
    const unsigned writes = gfx_shader_guest_writes(shader);
    const int uses_gpa = !!(writes & RC_EFFECT_WRITES_GPA);
    if (uses_gpa ? (d->opcode != OP_DISPATCH || !d->gpa_recorded || !d->gpa_count) :
                   (d->gpa_count || d->gpa_recorded || writes != RC_EFFECT_WRITES_BUFFER)) return;
    const ResourceNativeEmission emission = resource_effects_native_emission(d->commands);
    if (emission.untracked || emission.mixed || emission.emissions != 1 ||
        (uses_gpa && emission.recording.part != d->gpa_binding_part) || !emission.recording.part ||
        emission.recording.command != (uint64_t)(uintptr_t)ex->cb ||
        emission.epoch != vk_sync_graphics_queue_epoch()) return;
    d->physical_writer_part = emission.recording.part;
    d->physical_scratch_members = scratch_write != NULL;
    const VkGpaNativeFootprint *base = uses_gpa ? vk_gpa_write_footprint(d->gpa) : NULL;
    EffectInputCapture *original = effect_capture_for_shader(ex, NVN_STAGE_CS);
""" + text[end:]
    text = one(text, "    if (other_writes || !base || !original || original->shader != shader || info->pool ||",
        "    if (other_writes || (uses_gpa && (!base || !original || !original->narrowed)) ||\n"
        "        !original || original->shader != shader || info->pool ||")
    text = one(text, "    VkGpaNativeRange ranges[MAX_BINDINGS * 2];",
        "    VkGpaNativeRange ranges[MAX_BINDINGS * 2 + 1];")
    text = one(text, "    uint32_t n = 0, count = 0, gpa_bindings = 0;",
        "    uint32_t n = 0, count = 0, gpa_bindings = 0;\n"
        "    if (scratch_write) ranges[n++] = *scratch_write;")
    text = one(text, "            if (!same_packed_storage(binding->buffer, d->gpa_binding_descriptor) || gpa_bindings++)",
        "            if (!uses_gpa || !same_packed_storage(binding->buffer, d->gpa_binding_descriptor) || gpa_bindings++)")
    text = one(text, "            uint64_t rounded;\n"
        "            if (!selected || !selected->written",
        "            uint64_t rounded;\n"
        "            uint64_t bytes = selected ? selected->authority_size : 0;\n"
        "            if (!uses_gpa && selected && !effect_storage_whole(selected, &bytes)) {\n"
        '                failure = "unbounded-storage-buffer";\n'
        "                break;\n"
        "            }\n"
        "            if (!selected || !selected->written")
    text = one(text, "            if (!selected || !selected->written || !same_packed_storage(binding->buffer, selected->descriptor) ||\n"
        "                binding->buffer.buffer != selected->span.buffer || binding->buffer.offset != selected->span.offset ||\n"
        "                selected->authority_size < binding->buffer.range ||\n"
        "                (selected->authority_size > binding->buffer.range &&\n"
        "                    (!effect_storage_whole(selected, &rounded) || rounded != selected->authority_size)) ||\n"
        "                !vk_mem_physical_shader_buffer_write(&selected->span, selected->authority_size, ranges + n, &added)) {\n"
        "                failure = \"selected-storage-buffer\";\n                break;\n            }",
        """            if (!selected || !selected->written) failure = "storage-buffer-no-original-output";
            else if (!same_packed_storage(binding->buffer, selected->descriptor) ||
                     binding->buffer.buffer != selected->span.buffer || binding->buffer.offset != selected->span.offset)
                failure = "storage-buffer-selected-carrier";
            else if (bytes < binding->buffer.range || (uses_gpa && bytes > binding->buffer.range &&
                     (!effect_storage_whole(selected, &rounded) || rounded != bytes)))
                failure = "storage-buffer-authority-domain";
            else if (!vk_mem_physical_shader_buffer_write(&selected->span, bytes, ranges + n, &added))
                failure = "storage-buffer-native-placement";
            if (failure) break;""")
    text = one(text, "(PhysicalWriterMember){RC_REGISTRY_BUFFER, selected->addr, selected->authority_size, 0};",
        "(PhysicalWriterMember){RC_REGISTRY_BUFFER, selected->addr, bytes, 0};")
    return one(text, "    if (!failure && (gpa_bindings != 1 || !count ||",
        "    if (!failure && (gpa_bindings != (uint32_t)uses_gpa || !count ||")


def draw(text):
    if 'resource_effects_record_buffer_part(d->commands)' in text:
        text = one(text, "        (resource_effects_is_opaque(d->commands) || d->gpa || d->opcode == OP_CLEAR_BUF)) {",
            "        (resource_effects_is_opaque(d->commands) || d->gpa || d->opcode == OP_CLEAR_BUF ||\n"
            "            d->opcode == OP_UPDATE_UB)) {")
    text = one(text, "static void physical_writer_dispatch_issued(VkExec *, const VkPipeInfo *, const GfxShader *, int other_writes);",
        "static void physical_writer_dispatch_issued(VkExec *, const VkPipeInfo *, const GfxShader *, int other_writes,\n"
        "                                            const VkGpaNativeRange *scratch_write);")
    text = one(text, "    uint32_t physical_buffer_members, physical_image_members;",
        "    uint64_t physical_writer_part;\n"
        "    uint32_t physical_buffer_members, physical_image_members, physical_scratch_members;")
    text = one(text, "    physical_writer_dispatch_issued(ex, info, cs, other_writes);",
        "    physical_writer_dispatch_issued(ex, info, cs, other_writes, NULL);")
    text = one(text, "            if (d->physical_writes && d->gpa_binding_part == part)",
        "            if (d->physical_writes && d->physical_writer_part == part)")
    start = text.index("static void op_dispatch_ind(VkExec *ex")
    end = text.index("\nstatic void op_update_ub", start)
    body = text[start:end]
    body = one(body, "    RWT_CALL(RWT_STAGE_STATE, vk_exec_barrier_dispatch(ex));",
        "    const int pass_end = ex->recorded + !!ex->in_pass;\n"
        "    vk_exec_pass_end(ex);\n"
        "    int other_writes = ex->recorded != pass_end || ex->nfbl != 0 || vk_dump_armed;\n"
        "    RWT_CALL(RWT_STAGE_STATE, vk_exec_barrier_dispatch(ex));")
    body = one(body, "    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;",
        "    const int before_flat = ex->recorded;\n"
        "    if (!flat3d_preflight(ex, &cs, &flat_stage, 1)) return;\n"
        "    other_writes |= before_flat != ex->recorded;")
    body = one(body, "    if (cx->B.c0_valid[2]) {   // the shader binds c0",
        "    VkGpaNativeRange scratch_write = {0};\n"
        "    if (cx->B.c0_valid[2]) {   // the shader binds c0")
    body = one(body, "        vkCmdCopyBuffer(ex->cb, ip.buffer, cx->B.c0_buf[2], 1, &cp);",
        """        vkCmdCopyBuffer(ex->cb, ip.buffer, cx->B.c0_buf[2], 1, &cp);
        if (effect_current && effect_current->possible_linear_writes &&
            resource_effects_is_opaque(effect_current->commands)) {
            const CbRes *owner = cb_res(ex);
            for (int i = 0; i < owner->nchunks; ++i) {
                const Chunk *chunk = &owner->chunks[i];
                if (chunk->buf != cx->B.c0_buf[2] || cp.dstOffset > chunk->used) continue;
                const VkMemSpan span = {.buffer = chunk->buf, .offset = cp.dstOffset, .avail = chunk->used - cp.dstOffset,
                                        .alloc = chunk->alloc, .alloc_offset = cp.dstOffset, .cls = VK_MCLS_SCRATCH};
                if (vk_mem_physical_buffer_write(&span, cp.size, &scratch_write)) break;
            }
            other_writes |= scratch_write.memory == VK_NULL_HANDLE;
        }
        """.rstrip())
    body = one(body, "    storage_images_written(ex, 1);",
        "    storage_images_written(ex, 1);\n"
        "    physical_writer_dispatch_issued(ex, info, cs, other_writes, scratch_write.memory ? &scratch_write : NULL);")
    return text[:start] + body + text[end:]


def main():
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("parent", type=Path)
    parser.add_argument("out", type=Path)
    args = parser.parse_args()
    verified = json.loads((args.parent / "verified-build.json").read_bytes())
    archive = args.parent / "source-overlay.zip"
    assert sha256(archive.read_bytes()).hexdigest() == verified["archive_sha256"]
    files = {}
    (args.out / "runtime").mkdir(parents=True, exist_ok=True)
    with ZipFile(archive) as bundle:
        for name, transform in {"vk_exec_draw.c": draw, "vk_native_writer_set.inc": writer}.items():
            source = "runtime/" + name
            raw = bundle.read(source)
            data = transform(raw.decode()).encode()
            (args.out / source).write_bytes(data)
            files[source] = {"parent": sha256(raw).hexdigest(), "candidate": sha256(data).hexdigest()}
    manifest = args.out / "composition-manifest.json"
    manifest.write_text(json.dumps({"parent_exe_sha256": verified["sha256"], "files": files,
        "rebuild_units": ["vk_exec_draw.c"]}, indent=2) + "\n", encoding="utf8")
    print(manifest, sha256(manifest.read_bytes()).hexdigest())


if __name__ == "__main__":
    main()
