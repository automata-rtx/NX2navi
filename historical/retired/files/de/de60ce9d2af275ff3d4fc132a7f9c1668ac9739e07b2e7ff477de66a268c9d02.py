"""Exercise the graphics input frontier in the actual replay owner."""

import os
from pathlib import Path
import subprocess
import tempfile

from ordered_dispatch_preparation_check import REPLAY, between, function


STUBS = r'''
#include <assert.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>

typedef struct { uint32_t op, payload; } op_hdr;
typedef struct { uint64_t fence, resource_op, resource_next; } VkExec;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { unsigned selected; } VkExecGraphicsDraw;
typedef struct { RcRegistryPosition read; } VkExecGpaSampleScope;
typedef enum {
    VK_EXEC_GRAPHICS_COMPAT, VK_EXEC_GRAPHICS_NOOP, VK_EXEC_GRAPHICS_READY,
    VK_EXEC_GRAPHICS_NEEDS_ORDERED, VK_EXEC_GRAPHICS_STOPPED, VK_EXEC_GRAPHICS_UNAVAILABLE,
} VkExecGraphicsResult;
typedef enum {
    VK_SYNC_PROGRESS_UNAVAILABLE, VK_SYNC_PROGRESS_COMPLETE, VK_SYNC_PROGRESS_STOPPED,
    VK_SYNC_PROGRESS_STOPPED_AFTER_CUT,
} VkSyncProgressResult;
enum { OP_DRAW = 1, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_DRAW_MESH, OP_DRAW_MESH_IND };
enum { RC_REGISTRY_OK = 0, PW_OP = 3 };
static VkExec *active;
static VkExecGraphicsDraw earlier = {11}, blocked = {12};
static unsigned seals, probes, ordered_calls, drains, declarations, cancellations;
static unsigned physical_drops, prefix_settlements;
static int stopping, lost, failed, stale, prior_writer;
static VkExecGpaSampleScope sample_scope;

static int vk_sync_stopping(void) { return stopping; }
static int vk_device_is_lost(void) { return lost; }
static int vk_exec_recording_failed(void) { return failed; }
static int *rc_registry_runtime(void) { return &failed; }
static RcRegistryPosition vk_exec_resource_position(void) {
    return (RcRegistryPosition){active->fence, active->resource_op * 2};
}
static int rc_registry_declare_through(int *registry, RcRegistryPosition position) {
    assert(registry == &failed);
    assert(position.scene == active->fence && position.ordinal == (active->resource_next + 1) * 2);
    ++seals;
    return RC_REGISTRY_OK;
}
static const void *nvn_op_payload(const op_hdr *op) { return &op->payload; }
static void rt_fatal(const char *message) { (void)message; abort(); }

static VkExecGraphicsResult vk_exec_graphics_draw_prepare(VkExec *ex, uint32_t opcode,
        const void *payload, int ordered, RcRegistryPosition attempted,
        VkExecGpaSampleScope **sample_pending, VkExecGraphicsDraw **draw) {
    assert(ex == active && opcode == OP_DRAW && ex->resource_op == ex->resource_next + 1);
    uint32_t token = *(const uint32_t *)payload;
    if (!ordered) {
        ++probes;
        assert(!*draw && !sample_pending && !attempted.scene);
        *draw = token == earlier.selected ? &earlier : &blocked;
        return token == earlier.selected ? VK_EXEC_GRAPHICS_READY : VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    }
    ++ordered_calls;
    assert(drains && *draw == &blocked && blocked.selected == token && sample_pending && !*sample_pending);
    if (prior_writer && !attempted.scene) {
        sample_scope.read = vk_exec_resource_position();
        *sample_pending = &sample_scope;
        return VK_EXEC_GRAPHICS_NEEDS_ORDERED;
    }
    if (prior_writer) assert(attempted.scene == sample_scope.read.scene && attempted.ordinal == sample_scope.read.ordinal);
    return VK_EXEC_GRAPHICS_READY;
}
static int vk_exec_graphics_draw_current(const VkExec *ex, uint32_t op, const void *payload,
                                         const VkExecGraphicsDraw *draw) {
    assert(ex == active && op == OP_DRAW && ex->resource_op == ex->resource_next + 1);
    return !stale && draw->selected == *(const uint32_t *)payload;
}
static void vk_exec_graphics_draw_cancel(VkExecGraphicsDraw **draw) {
    assert(*draw);
    *draw = NULL;
    ++cancellations;
}
static void group_drain(VkExec *ex, int why) {
    assert(ex == active && !ex->resource_op && why == PW_OP);
    ++drains;
}
static void cancel_recording(void) { ++cancellations; }
static void vk_exec_gpa_sample_cancel(VkExecGpaSampleScope *scope) {
    assert(scope == &sample_scope);
}
static void vk_exec_graphics_draw_release_gpa_inputs(VkExecGraphicsDraw *draw) {
    assert(draw == &blocked && !active->resource_op);
    ++physical_drops;
}
static VkSyncProgressResult vk_exec_gpa_sample_settle(VkExecGpaSampleScope *scope, RcRegistryPosition *attempted) {
    assert(scope == &sample_scope && !active->resource_op && scope->read.ordinal == 2 * (active->resource_next + 1));
    assert(physical_drops == 1 && !prefix_settlements);
    ++prefix_settlements;
    *attempted = scope->read;
    return VK_SYNC_PROGRESS_COMPLETE;
}
static void vk_exec_required_graphics_unavailable(VkExec *ex, uint32_t op, const char *why) {
    assert(ex == active && op == OP_DRAW && why);
    failed = 1;
}
'''


CHECKS = r'''
int main(void) {
    VkExec ex = {.fence = 20, .resource_next = 6};
    const op_hdr ops[2] = {{OP_DRAW, 11}, {OP_DRAW, 12}};
    active = &ex;
    VkExecGraphicsDraw *pending = NULL;
    int ordered = 0;
    assert(probe_group(&ex, ops, ops + 2, &pending, &ordered) == &ops[1]);
    assert(pending == &blocked && ordered);
    assert(probes == 2 && declarations == 1 && seals == 2 && !drains);
    assert(ex.resource_next == 7 && !ex.resource_op);
    assert(prepare_ordered_graphics(&ex, &ops[1], ordered, &pending) == VK_EXEC_GRAPHICS_READY);
    assert(probes == 2 && ordered_calls == 1 && declarations == 1 && seals == 3 && drains == 1);
    assert(ex.resource_next == 7 && !ex.resource_op && pending == &blocked);
    vk_exec_graphics_draw_cancel(&pending);

    pending = &blocked;
    prior_writer = 1;
    assert(prepare_ordered_graphics(&ex, &ops[1], 1, &pending) == VK_EXEC_GRAPHICS_READY);
    assert(ordered_calls == 3 && physical_drops == 1 && prefix_settlements == 1);
    assert(ex.resource_next == 7 && !ex.resource_op && pending == &blocked && declarations == 1);
    vk_exec_graphics_draw_cancel(&pending);
    prior_writer = 0;

    stale = 1;
    VkExecGraphicsResult result = prepare_ordered_graphics(&ex, &ops[0], 0, &pending);
    assert(!graphics_input_finished(&ex, &ops[0], result) && failed);
    assert(result == VK_EXEC_GRAPHICS_UNAVAILABLE && ex.resource_next == 7 && !ex.resource_op);
    vk_exec_graphics_draw_cancel(&pending);

    failed = 0;
    stopping = 1;
    unsigned prior_seals = seals;
    assert(!graphics_input_finished(&ex, &ops[0],
        graphics_input(&ex, &ops[0], 0, (RcRegistryPosition){0}, NULL, &pending)));
    assert(!failed && !pending && seals == prior_seals && cancellations == 4);
}
'''


def main():
    source = REPLAY.read_text(encoding="utf-8")
    frontier = "\n".join(function(source, n) for n in
                         ("graphics_input", "graphics_input_finished", "prepare_ordered_graphics"))
    group = function(source, "group_start")
    probe = between(group, "        VkExecGraphicsDraw *draw = NULL;", "        if (cut)")
    wrapper = """
static const op_hdr *probe_group(VkExec *ex, const op_hdr *start, const op_hdr *end,
                                 VkExecGraphicsDraw **boundary, int *ordered_boundary) {
    for (const op_hdr *o = start; o != end; ++o) {
""" + probe + """
        ++ex->resource_next;
        declarations += !graphics_noop;
        assert(draw == &earlier);
    }
    return end;
}
"""
    cc = Path(os.environ["CC"])
    env = dict(os.environ, PATH=str(cc.parent) + os.pathsep + os.environ.get("PATH", ""))
    with tempfile.TemporaryDirectory(prefix="ordered-graphics-frontier-") as tmp:
        c = Path(tmp) / "check.c"
        exe = c.with_suffix(".exe")
        c.write_text("\n".join((STUBS, function(source, "graphics_opcode"), frontier, wrapper, CHECKS)), encoding="utf-8")
        subprocess.run([str(cc), "-std=gnu11", "-O1", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=undefined", "-fsanitize-trap=all", str(c), "-o", str(exe)], env=env, check=True)
        subprocess.run([str(exe)], env=env, check=True, timeout=20)
    print("Ordered graphics: exact input position, owned cold cut, warm prefix and stop passed")


if __name__ == "__main__":
    main()
