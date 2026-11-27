$ErrorActionPreference = 'Stop'
$here = $PSScriptRoot
$base = (Resolve-Path "$here/../resource-core-hybrid-player-partial-prefix/inputs/runtime").Path
$lane = "$here/lane/runtime"
function Read-Source($file) {
    [IO.File]::ReadAllText("$base/$file").Replace("`r`n", "`n")
}
function Write-Source($file, $source) {
    [IO.File]::WriteAllText("$lane/$file", $source)
}
function Insert-After([string]$source, [string]$anchor, [string]$insertion) {
    $at = $source.IndexOf($anchor)
    if ($at -lt 0) { throw "Missing anchor $anchor" }
    $source.Insert($at + $anchor.Length, $insertion)
}
function Prepend-To([string]$source, [string]$anchor, [string]$insertion) {
    $at = $source.IndexOf($anchor)
    if ($at -lt 0) { throw "Missing anchor $anchor" }
    $source.Insert($at, $insertion.TrimEnd("`n") + "`n")
}

$f = 'nvn_api_cmd.c'
$s = Read-Source $f
$s = Prepend-To $s '#include "nvn_api.h"' "#include `"vk_exec_span_trace.h`"`n"
$s = Prepend-To $s 'static size_t copy_size' "#include `"nvn_exec_span_origins.inc`"`n`n"
$s = $s.Replace('static void copy_add(uintptr_t lo, uintptr_t hi, uint8_t *copy)', 'static void copy_add(uintptr_t lo, uintptr_t hi, uint8_t *copy, const cmd_t *recorder)')
$s = Insert-After $s 'pf->made_at = copies_made + 1;  // distinguish recordings even when the allocator recycles a handle' "`n    if (vk_exec_span_trace_enabled()) span_publish_recording(recorder, pf->made_at);"
$s = Insert-After $s 'o->plan_cookie = 0;' "`n    if (vk_exec_span_trace_enabled()) span_find_recording(o, 1);"
$s = $s.Replace('copy_add(lo, hi, copy);', 'copy_add(lo, hi, copy, o);')
$s = Insert-After $s 'cmd_reserve(o, body);' "`n    if (vk_exec_span_trace_enabled()) span_note_recording(o, reader, body);"
Write-Source $f $s

$f = 'vk_exec.c'
$s = Read-Source $f
$s = Prepend-To $s '#include "vk_exec.h"' "#include `"vk_exec_span_trace.h`"`n"
$s = Prepend-To $s 'static const op_hdr *walk(VkExec *ex, const op_hdr *h, int depth, uint64_t owner) {' @'
#include "vk_exec_span_trace.inc"

'@
$s = Prepend-To $s 'void vk_exec_pass_begin(VkExec *ex) {' "static void span_pass(uintptr_t cb, const VkRenderingInfo *info);`n`n"
$s = Prepend-To $s '    vkCmdBeginRendering(ex->cb, &ri);' "    if (vk_exec_span_trace_enabled()) span_pass((uintptr_t)ex->cb, &ri);`n"
$s = Prepend-To $s 'void vk_exec_bc_owned_allocations_shutdown(void) {' "static void span_report(uint64_t frame, int64_t world_us, int final);`n`n"
$s = Insert-After $s 'void vk_exec_bc_owned_allocations_shutdown(void) {' @'

    if (vk_exec_span_trace_enabled())
        span_report(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), frame_step_world_us(), 1);
'@
$walk = $s.IndexOf('static const op_hdr *walk(VkExec *ex, const op_hdr *h, int depth, uint64_t owner) {')
$before = $s.Substring(0, $walk)
$s = $s.Substring($walk)
$s = $s.Replace('    size_t exec_cursor = SIZE_MAX;',@'
    const int trace_on = vk_exec_span_trace_enabled();
    const uint64_t frame = trace_on ? __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED) : 0;
    const int trace = trace_on && prepared && (frame & 3) == 1 && !depth;
    SpanDraw interrupted __attribute__((cleanup(span_resume))) = {.active = 0};
    if (span_draw.active) {
        interrupted = span_draw;
        span_draw.active = 0;
    }
    ExecSpanOrigins origins = {0};
    SpanShape parent = {0}, child = {0};
    unsigned child_index = 0, child_attempted = 0;
    size_t exec_cursor = SIZE_MAX;
    if (trace) {
        if (frame != span_frame) {
            if (!span_bytes) span_bytes = calloc(SPAN_CAPTURE_COUNT, sizeof *span_bytes);
            if (!span_closure) span_closure = calloc(SPAN_CLOSURE_COUNT, sizeof *span_closure);
            span_frame = frame;
            span_budget[0] = span_budget[1] = 1024 * 1024;
        }
        if (span_bytes && span_closure) {
            origins = nvn_exec_span_origins(owner);
            span_origin_missing += origins.incomplete;
            parent = span_capture(plan.commands, plan.bytes, origins.generation, 0);
            span_parent_missing += !parent.visit;
        }
    }
'@)
$s = $before + $s
$s = $s.Replace('            if (stop != h) {',@'
            if (stop != h) {
                if (trace && stop > h) span_grouped += ((uintptr_t)stop - (uintptr_t)h);
'@)
$s = Insert-After $s '            ROUTE_STAGE(route_declare, ROUTE_DECLARE);' @'

            if (trace && (h->op == OP_DRAW || h->op == OP_DRAW_IDX)) {
                span_draw_candidates++;
                size_t offset = (size_t)((const uint8_t *)h - plan.commands);
                while (child_index < origins.count && origins.child[child_index].end <= offset) {
                    child_index++;
                    child = (SpanShape){0};
                    child_attempted = 0;
                }
                const ExecSpanOrigin item = child_index < origins.count ? origins.child[child_index] : (ExecSpanOrigin){0};
                const int in_child = item.generation && offset >= item.begin && offset < item.end;
                const size_t local_offset = in_child ? offset - item.begin : offset;
                if (!span_draw.active && ((local_offset >> 3) * UINT64_C(0x9e3779b185ebca87) >> 61) == 0) {
                    SpanDraw next = {0};
                    span_observe(&next.level[0], parent, offset, 0);
                    if (in_child) {
                        if (!child_attempted++ && item.end <= plan.bytes)
                            child = span_capture(plan.commands + item.begin, item.end - item.begin, item.generation, 1);
                        span_observe(&next.level[1], child, local_offset, 1);
                    }
                    next.active = (next.level[0].visit || next.level[1].visit);
                    if (next.active) {
                        span_draw = next;
                        if (h->op == OP_DRAW) {
                            const p_draw *d = a;
                            const int64_t args[] = {d->count, d->instances, d->first, d->base_instance};
                            vk_exec_span_trace_piece(SPAN_DYNAMIC, args, sizeof args);
                        } else {
                            const p_draw_idx *d = a;
                            const int64_t args[] = {d->count, d->instances, d->base_vertex, d->base_instance};
                            vk_exec_span_trace_piece(SPAN_DYNAMIC, args, sizeof args);
                        }
                        span_draw.start = kern_now_ns();
                    }
                }
            }
'@
$s = Insert-After $s '            ROUTE_END(route_declare);' @'

            if (span_draw.active) {
                span_draw.declared = kern_now_ns() - span_draw.start;
                span_draw.start = kern_now_ns();
            }
'@
$s = Prepend-To $s '            if (coverage_draw) named_worker_draw_end(coverage_candidate);' @'
            if (span_draw.active) span_finish();
'@
$s = Prepend-To $s '    if (vk_exec_named_worker_coverage_enabled) named_worker_report_at_frame(n,' @'
    if (vk_exec_span_trace_enabled())
        span_report(__atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), frame_step_world_us(), 0);
'@
Write-Source $f $s

$f = 'vk_exec_draw.c'
$s = Read-Source $f
$s = Prepend-To $s '#include "vk_exec.h"' "#include `"vk_exec_span_trace.h`"`n"
$s = Prepend-To $s 'static void bind_resources(VkExec *ex,' "#include `"vk_exec_span_draw_capture.inc`"`n`n"
$s = Prepend-To $s '    vk_native_effect_publish(position, &native_effects);' @'
    if (vk_exec_span_trace_observing() && !ex->has_render_cond)
        span_declared_outputs(d, &native_effects);
'@
$s = Prepend-To $s '    cx->prepared_last = prepared;' @'
    if (vk_exec_span_trace_observing()) span_bound_descriptors(info, d, nd);
'@
$s = $s.Replace('    if (info->pool) {   // set 2: the texture and sampler pools',@'
    if (vk_exec_span_trace_observing())
        vk_exec_span_trace_piece(SPAN_OWNER, state->bound, sizeof state->bound);
    if (info->pool) {   // set 2: the texture and sampler pools
'@)
$s = Insert-After $s '        named_table_bind(ex, info, index, part, replay, cold);' @'

        if (vk_exec_span_trace_observing()) {
            const VkSamplerSetLease *lease = &sampler_sets[index].lease;
            const uint64_t table[] = {ex->dc->table_issue.pool, ex->dc->table_issue.authored,
                PL.logn, PL.unjournaled_images, lease->pool_id, lease->version, lease->policy};
            const uint64_t owner[] = {(uintptr_t)PL.sets[index], lease->generation, part};
            vk_exec_span_trace_piece(SPAN_TABLE, table, sizeof table);
            vk_exec_span_trace_piece(SPAN_OWNER, owner, sizeof owner);
        }
'@
$s = $s.Replace('    volume_observer_bound(ex, d, nd, info->pool);',@'
    if (!info->pool && vk_exec_span_trace_observing()) {
        const uint64_t no_table = 0;
        vk_exec_span_trace_piece(SPAN_TABLE, &no_table, sizeof no_table);
    }
    volume_observer_bound(ex, d, nd, info->pool);
'@)
$s = Insert-After $s '    vkCmdBindIndexBuffer(ex->cb, b, o, type);' "`n    if (vk_exec_span_trace_observing()) span_bound_index(b, o, type);"
$start = $s.IndexOf('static void op_draw(VkExec *ex,')
$end = $s.IndexOf('// Primitive restart of an indexed draw.', $start)
$t = $s.Substring($start, $end-$start)
$t = $t.Replace('        vkCmdDraw(ex->cb, n, inst, first, (uint32_t)d->base_instance);',@'
        vkCmdDraw(ex->cb, n, inst, first, (uint32_t)d->base_instance);
        if (vk_exec_span_trace_observing()) span_bound_index(VK_NULL_HANDLE, 0, VK_INDEX_TYPE_MAX_ENUM);
'@)
$t = Prepend-To $t '    storage_images_written(ex, 1);' @'
    vk_exec_span_trace_issued();
'@
# Use the original issuing branch for resource receipts, before regular/CPU input hooks release them.
$t = $t.Replace('        named_table_issued(ex);', @'
        if (vk_exec_span_trace_observing()) span_issued_inputs(ex);
        named_table_issued(ex);
'@)
$s = $s.Substring(0,$start) + $t + $s.Substring($end)
$start = $s.IndexOf('static void op_draw_idx(VkExec *ex,')
$end = $s.IndexOf('static void op_draw_idx_ind', $start)
$t = $s.Substring($start, $end-$start)
$t = Insert-After $t '        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, acquired.index_type);' "`n        if (vk_exec_span_trace_observing()) span_bound_index(sp.buffer, sp.offset, acquired.index_type);"
$t = Insert-After $t '        vkCmdBindIndexBuffer(ex->cb, sp.buffer, sp.offset, d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);' @'

        if (vk_exec_span_trace_observing()) span_bound_index(sp.buffer, sp.offset,
            d->itype == NVN_INDEX_TYPE_UNSIGNED_SHORT ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
'@
$t = Prepend-To $t '    named_table_issued(ex);' @'
    if (vk_exec_span_trace_observing()) span_issued_inputs(ex);
    vk_exec_span_trace_issued();
'@
$s = $s.Substring(0,$start) + $t + $s.Substring($end)
Write-Source $f $s

$f = 'texture_indirect_arena.inc'
$s = Read-Source $f
$s = Prepend-To $s '    r->marked = vk_pool_marks_enabled() != 0;' @'
    if (vk_exec_span_trace_observing()) {
        const uint64_t table[] = {r->lease.pool_id, r->lease.version, r->lease.policy,
            r->image_cursor, r->image_lineage, r->kinds, vk_texture_table_cut_pool(r->cut),
            vk_texture_table_cut_publication(r->cut)};
        const uint64_t owner[] = {(uintptr_t)indirect_pool.set[0], (uintptr_t)indirect_pool.set[1],
            r->lease.generation, part};
        vk_exec_span_trace_piece(SPAN_TABLE, table, sizeof table);
        vk_exec_span_trace_piece(SPAN_OWNER, owner, sizeof owner);
        vk_exec_span_trace_piece(SPAN_OFFSET, offsets, sizeof offsets);
    }
'@
Write-Source $f $s
