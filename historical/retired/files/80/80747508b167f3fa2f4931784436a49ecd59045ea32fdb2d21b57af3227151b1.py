"""Add the prior independently verified native image controls to the stage 11 driver."""

from pathlib import Path
from hashlib import sha256
import json

FOCUS = Path(__file__).resolve().parent
BUILD = FOCUS.parents[1]
REFERENCE = BUILD / "resource-core-hybrid-07/focused-native"
ARCHIVED = REFERENCE / "ee659198-content"


def augment(out, original, put, one, overrides):
    archive = json.loads((ARCHIVED / "verified-probe.json").read_bytes())["source_overlay"]
    for name in ("focused_compute_probe.inc", "focused_compute_reader.inc", "focused_compute_issue.inc",
                 "focused_compute_issue.h", "focused_compute_reader_spv.h"):
        path = "runtime/" + name
        raw = (ARCHIVED / "inputs" / path).read_bytes()
        if sha256(raw).hexdigest() != archive[path]:
            raise ValueError(f"Prior native image control differs from its exact staged source: {name}")
        if name == "focused_compute_probe.inc":
            source = raw.decode("utf-8")
            marker = "static int opaque_notes;"
            source = one(source, marker, marker + """
int focused_compute_opaque_request(uint64_t address) {
    return opaque_alias && address == opaque_alias;
}
""")
            raw = source.encode("utf-8")
        overrides[path] = raw
    attachment = FOCUS / "attachment.inc"
    if attachment.is_file():
        overrides["runtime/focused_plane_attachment.inc"] = attachment.read_bytes()
    # All previously classified mechanisms keep their original fixture branches.
    probe = original("vk_exec_probe.c")
    marker = 'int probe_vkexec(void) {'
    declarations = """#define FOCUSED_NATIVE_CUSTODY 1
#define FOCUSED_NATIVE_EFFECTS 1
#include "focused_compute_probe.inc"
"""
    if attachment.is_file():
        declarations += '#include "focused_plane_attachment.inc"\n'
    probe = one(probe, marker, declarations + "\n" + marker)
    action = "focused_playable_test(b, guest, (unsigned)atoi(held))"
    selection = """    const char *held = getenv("NX2NAVI_PROBE_CUSTODY");
    if (held) {"""
    if attachment.is_file():
        action = "held ? " + action + " : focused_attachment_test(b, guest)"
        selection = selection.replace("if (held)", 'if (held || getenv("NX2NAVI_PROBE_FOCUSED_ATTACHMENT"))')
    marker = '    const int c0 = getenv("NX2NAVI_PROBE_FOCUSED_C0") != NULL;'
    probe = one(probe, marker, selection + f"""
        const int bad = {action};
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }}
""" + marker)
    ordered = FOCUS / "attachment_order.inc"
    if ordered.is_file():
        overrides["runtime/focused_attachment_order.inc"] = ordered.read_bytes()
        start = 'int probe_vkexec(void) {'
        probe = one(probe, start, '#include "focused_attachment_order.inc"\n\n' + start)
        scope = '    const char *held = getenv("NX2NAVI_PROBE_CUSTODY");'
        probe = one(probe, scope, """    const char *ordered = getenv("NX2NAVI_PROBE_ATTACHMENT_ORDER");
    if (ordered) {
        __atomic_store_n(&attachment_world_entered, 1, __ATOMIC_RELAXED);
        const int bad = focused_attachment_order_test(b, guest, (unsigned)atoi(ordered));
        b->finish();
        vk_pipeline_shutdown();
        vk_exec_draw_shutdown();
        vk_exec_xfer_shutdown();
        vk_backend_shutdown();
        return bad || vk_validation_errors_total();
    }
""" + scope)
    put("vk_exec_probe.c", probe)

    execute = original("vk_exec.c")
    marker = "    return focused_sampler_finish_recording(focus, ex->fence);"
    put("vk_exec.c", one(execute, marker,
        "    extern int focused_compute_finish_recording(int);\n"
        "    return focused_compute_finish_recording(focused_sampler_finish_recording(focus, ex->fence));"))

    draw = original("vk_exec_draw.c")
    marker = "static void op_dispatch(VkExec *ex, const p_dispatch *d) {"
    draw = one(draw, marker, '#include "focused_compute_issue.inc"\n\n' + marker)
    for command, opcode in (("vkCmdDispatch(ex->cb, (uint32_t)d->x, (uint32_t)d->y, (uint32_t)d->z);", "OP_DISPATCH"),
                            ("vkCmdDispatchIndirect(ex->cb, ip.buffer, ip.offset);", "OP_DISPATCH_IND")):
        anchor = f"    {command}"
        draw = one(draw, anchor, f"    focused_compute_issue_record(ex, info, {opcode}, 0);\n" + anchor)
    marker = "    declare_canonical_image_effects(d->commands, &native_effects);"
    draw = one(draw, marker, """
    extern int focused_compute_opaque_request(uint64_t);
    if (opcode == OP_CLEAR_BUF && focused_compute_opaque_request(((const p_clear_buf *)payload)->addr))
        native_effects.unknown = 1;
""" + marker)
    if ordered.is_file():
        start = "static void op_dispatch(VkExec *ex, const p_dispatch *d) {"
        draw = one(draw, start, "unsigned focused_ordered_opaque(const prog_t *, uint32_t);\n" + start)
        direct = draw.index(start)
        finish = draw.index("\n}\n", direct)
        old = "    storage_images_written(ex, 1);"
        command = """    const unsigned opaque_control = focused_ordered_opaque(ex->prog, OP_DISPATCH);
    storage_images_written(ex, opaque_control != 3 && opaque_control != 4);
    if (opaque_control) {
        const RcRegistryPosition at = vk_exec_resource_position();
        printf("focused-attachment-order: dispatch=%u scene=%llu ordinal=%llu stamp=%d\\n", opaque_control,
               (unsigned long long)at.scene, (unsigned long long)at.ordinal, opaque_control != 3 && opaque_control != 4);
    }"""
        draw = draw[:direct] + one(draw[direct:finish], old, command) + draw[finish:]
        anchor = "    declare_canonical_image_effects(d->commands, &native_effects);"
        draw = one(draw, anchor, "    if (focused_ordered_opaque(d->program, opcode)) native_effects.unknown = 1;\n" + anchor)
    put("vk_exec_draw.c", draw)
    # Exact supervised controls for known-unhanded C and physical owner reclamation.
    archived = (ARCHIVED / "inputs/runtime/vk_texture.c").read_text(encoding="utf-8")
    suffix = archived[archived.index("\nvoid focused_texture_retire("):]
    put("vk_texture.c", original("vk_texture.c") + suffix)
    archived = (ARCHIVED / "inputs/runtime/vk_memory.c").read_text(encoding="utf-8")
    memory = original("vk_memory.c")
    marker = "static void destroy_dead(VkCtx *c, const Dead *d) {"
    memory = one(memory, marker, "static VkImage focused_retired_image;\n"
                 "static int focused_retired_views, focused_destroyed;\n" + marker)
    marker = "    if (d->destroyed) d->destroyed(d->context);"
    memory = one(memory, marker,
        "    if (d->handle == (uint64_t)(uintptr_t)focused_retired_image && d->kind == DEAD_IMAGE_VMA)\n"
        "        __atomic_store_n(&focused_destroyed, 1, __ATOMIC_RELEASE);\n" + marker)
    suffix = archived[archived.index("\nint focused_native_snapshot("):]
    put("vk_memory.c", memory + suffix)

    transfer = original("vk_exec_xfer.c")
    anchor = "    case OP_CLEAR_BUF: clear_buf(ex, payload); break;"
    transfer = one(transfer, anchor, """    case OP_CLEAR_BUF: {
        extern void focused_compute_mark_opaque(uint64_t);
        int recorded = ex->recorded;
        clear_buf(ex, payload);
        if (ex->recorded > recorded) focused_compute_mark_opaque(((const p_clear_buf *)payload)->addr);
        break;
    }""")
    put("vk_exec_xfer.c", transfer)

    # Eliminate only the receipt throttle from already-verified code for these isolated arms.
    for name, previous, substitute in (
        ("vk_image_plane_draw.inc",
         "    if (stage >= 8 || __atomic_exchange_n(&reported[stage], window, __ATOMIC_RELAXED) == window) return;",
         "    if (stage >= 8) return;"),
        ("vk_native_image_plane_memory.inc",
         "    if (__atomic_exchange_n(&reported[index][!!cached], window, __ATOMIC_RELAXED) == window) return;", ""),
        ("vk_texture_uses.h", "__atomic_exchange_n(&reported[opcode], window, __ATOMIC_RELAXED) != window)", "1)"),
    ):
        put(name, one(original(name), previous, substitute))
    if attachment.is_file():
        name = "vk_native_image_plane_memory.inc"
        clock = "    const int64_t world = frame_step_world_us();"
        put(name, one(original(name), clock,
            "    extern int focused_attachment_world_entered(void);\n"
            "    const int64_t world = focused_attachment_world_entered() ? 0 : frame_step_world_us();"))
    return {"compute_control_source_sha256": archive["runtime/focused_compute_reader_spv.h"],
            "attachment_included": attachment.is_file()}

