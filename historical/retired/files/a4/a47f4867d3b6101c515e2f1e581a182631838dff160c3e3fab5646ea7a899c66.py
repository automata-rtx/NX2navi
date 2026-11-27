from pathlib import Path
import difflib
stage=Path('build/private-inline-update-backing')
patch=[]
def edit(name,fn):
 p=Path(name);a=(stage/p).read_text();b=fn(a);assert a!=b
 (stage/p).write_text(b,encoding='utf-8',newline='\n');patch.extend(difflib.unified_diff(a.splitlines(keepends=True),b.splitlines(keepends=True),'a/'+name,'b/'+name))
def once(s,a,b):
 assert s.count(a)==1,(s.count(a),a[:135]);return s.replace(a,b,1)

def header(s):
 a='void vk_exec_draw_update_drop(VkExecUpdateDestination *);'
 return once(s,a,a+'''
typedef enum { VK_EXEC_UNIFORM_UPDATE_NONE, VK_EXEC_UNIFORM_UPDATE_READY, VK_EXEC_UNIFORM_UPDATE_STALE }
    VkExecUniformUpdateRead;
VkExecUniformUpdateRead upd_read_uniform(const VkExec *, uint64_t address, uint64_t bytes, void *out);
void vk_exec_draw_update_history_end(uint64_t scene);''')

def draw(s):
 start=s.index('// The inline uniform updates of the submission being replayed,')
 end=s.index('static int uniform_pointer_value(',start)
 s=s[:start]+'''// Each pointer-read payload names a native inline producer already recorded by this scene. Store the
// selected backing-relative writes and actual buffer offset until the last CPU consumer finishes recording.
#define UPD_N 4096
typedef struct {
    uint64_t lo, hi;
    const uint8_t *data; // borrowed from the active recording, independent of mapped scratch retirement
    VkMemSpan span;
    RcInterval *writes;
    uint32_t count;
    RcRegistryPosition written;
} InlineUpdate;
static struct {
    uint64_t fence;
    uint32_t n;
    int watched;
    InlineUpdate u[UPD_N];
} UPD;

static void upd_begin(const VkExec *ex) {
    if (!UPD.fence) UPD.fence = ex->fence;
    if (UPD.fence != ex->fence) rt_fatal("vk: inline uniform history still names an earlier recorder");
}

void vk_exec_draw_update_history_end(uint64_t scene) {
    if (!UPD.fence) return;
    if (UPD.fence != scene) rt_fatal("vk: closing a different inline uniform recorder");
    if (UPD.watched && rc_registry_produced_scene_end(rc_registry_runtime(), scene) != RC_REGISTRY_OK)
        rt_fatal("vk: inline uniform producer history lost its recorder");
    uint32_t count = UPD.n < UPD_N ? UPD.n : UPD_N;
    for (uint32_t i = 0; i < count; i++) {
        free(UPD.u[i].writes);
        UPD.u[i] = (InlineUpdate){0};
    }
    UPD.fence = 0;
    UPD.n = 0;
    UPD.watched = 0;
}

static void upd_note(const VkExec *ex, const p_update_ub *op, VkMemSpan span,
                     VkExecUpdateDestination *destination) {
    if (UPD.n == UINT32_MAX) rt_fatal("vk: inline uniform order exhausted");
    InlineUpdate *entry = &UPD.u[UPD.n++ % UPD_N];
    free(entry->writes);
    *entry = (InlineUpdate){.lo = op->dst, .hi = op->dst + op->size, .data = op->data,
        .span = span, .writes = destination->writes, .count = destination->count,
        .written = {ex->fence, ex->resource_op * 2 + 1}};
    destination->writes = NULL;
}

// The native buffer must have consumed these exact backing bytes. Aliases through another guest VA can match;
// a different native mirror of the same host memory requires its own ordered visibility proof.
static VkExecUniformUpdateRead upd_match(const InlineUpdate *entry, const VkMemSpan *selected, const RcInterval *ranges,
                     uint32_t count, uint64_t address, uint64_t size, uint64_t *base) {
    int intersects = 0, complete = count != 0;
    uint64_t offset = selected->offset >= entry->span.offset ? selected->offset - entry->span.offset : UINT64_MAX;
    uint64_t length = entry->hi - entry->lo;
    for (uint32_t i = 0; i < count; i++) {
        const RcInterval *read = &ranges[i];
        uint64_t consumed = 0;
        for (uint32_t j = 0; j < entry->count; j++) {
            const RcInterval *write = &entry->writes[j];
            if (!rc_range_overlap(write->range, read->range)) continue;
            intersects = 1;
            uint64_t start = read->range.offset + consumed;
            if (offset >= length || write->range.offset > start ||
                write->range.offset + write->range.size <= start) continue;
            uint64_t from = write->address - entry->lo + start - write->range.offset;
            if (from < offset || from - offset != read->address - address + consumed) continue;
            uint64_t bytes = write->range.offset + write->range.size - start;
            if (bytes > read->range.size - consumed) bytes = read->range.size - consumed;
            consumed += bytes;
        }
        complete &= consumed == read->range.size;
    }
    if (!intersects) return VK_EXEC_UNIFORM_UPDATE_NONE;
    if (!complete || entry->span.buffer != selected->buffer || offset >= length || size > length - offset)
        return VK_EXEC_UNIFORM_UPDATE_STALE;
    *base = offset;
    return VK_EXEC_UNIFORM_UPDATE_READY;
}

VkExecUniformUpdateRead upd_read_uniform(const VkExec *ex, uint64_t address, uint64_t bytes, void *out) {
    if (UPD.fence != ex->fence || !UPD.n || !bytes || bytes > UINT64_MAX - address) return VK_EXEC_UNIFORM_UPDATE_NONE;
    uint32_t top = vk_exec_upd_top(UPD.n);
    VkMemSpan span = {0};
    VkMemSpanCapture *hold = NULL;
    uint32_t count = 0;
    RcInterval *ranges = NULL;
    if (vk_mem_span_native_input(address, bytes, 0, &span, &hold) == RC_REGISTRY_OK)
        count = vk_mem_span_input_intervals(hold, address, bytes, &ranges);
    VkExecUniformUpdateRead result = VK_EXEC_UNIFORM_UPDATE_NONE;
    for (uint32_t i = top, end = top > UPD_N ? top - UPD_N : 0; i-- > end;) {
        const InlineUpdate *entry = &UPD.u[i % UPD_N];
        uint64_t offset = 0;
        if (!entry->count || !count) {
            if (address >= entry->hi || address + bytes <= entry->lo) continue;
            result = VK_EXEC_UNIFORM_UPDATE_STALE;
            break;
        }
        result = upd_match(entry, &span, ranges, count, address, bytes, &offset);
        if (result == VK_EXEC_UNIFORM_UPDATE_NONE) continue;
        if (result == VK_EXEC_UNIFORM_UPDATE_READY) {
            RcRegistryPosition read = vk_exec_resource_position();
            if (!UPD.watched || !vk_mem_span_capture_current(hold, &span) ||
                rc_registry_read_produced_at(rc_registry_runtime(), ranges, count, entry->written, read) != RC_REGISTRY_OK ||
                !vk_mem_span_capture_current(hold, &span)) result = VK_EXEC_UNIFORM_UPDATE_STALE;
            else memcpy(out, entry->data + offset, (size_t)bytes);
        }
        break;
    }
    free(ranges);
    vk_mem_span_capture_release(&hold);
    return result;
}

'''+s[end:]
 s=once(s,'''    vk_exec_frame.ub_updates++;
    if (ex->in_pass) vk_exec_frame.ub_pass_breaks++;''','''    upd_begin(ex);
    vk_exec_frame.ub_updates++;
    if (ex->in_pass) vk_exec_frame.ub_pass_breaks++;''')
 s=once(s,'''    if (destination->hold) {
        int visible = vk_mem_span_input_cpu_visible(destination->hold);
        note_buffer_written(ex, u->dst, u->size, &sp,''','''    if (destination->hold) {
        if (!UPD.watched)
            UPD.watched = rc_registry_produced_scene_begin(rc_registry_runtime(), ex->fence) == RC_REGISTRY_OK;
        int visible = vk_mem_span_input_cpu_visible(destination->hold);
        note_buffer_written(ex, u->dst, u->size, &sp,''')
 s=once(s,'    upd_note(ex, u);','    upd_note(ex, u, sp, destination);')
 # Keep the peer's uniform-pointer API. An indirect storage pointer needs the same tri-state inline result.
 old_start=s.index('static uint64_t ptr_addr(')
 old_end=s.index('\n// vk_dump.c:',old_start)
 s=s[:old_start]+'''static int ptr_addr_checked(const VkExec *ex, int st, const GfxShaderRes *r, uint64_t *out) {
    p_bind_buf tmp;
    int ubo, refused = 0;
    *out = 0;
    const p_bind_buf *b = ssbo_direct_checked(ex, st, r, &ubo, &tmp, &refused);
    if (refused) return 0;
    uint64_t offset = r->ptr - 1u;
    if (!b || !b->addr || (b->size && b->size < offset + sizeof *out)) return 1;
    if (offset + sizeof *out > UINT64_MAX - b->addr) return 0;
    uint64_t address = b->addr + offset;
    VkExecUniformUpdateRead update = upd_read_uniform(ex, address, sizeof *out, out);
    if (update == VK_EXEC_UNIFORM_UPDATE_STALE) return 0;
    if (update == VK_EXEC_UNIFORM_UPDATE_READY) return 1;
    // Non-inline pointer tables are still the legacy storage provider. They never retry after a claimed
    // inline producer loses its exact mapping or write order.
    VkMemSpan sp;
    if (vk_mem_lookup(address, sizeof *out, &sp)) memcpy(out, (const void *)(uintptr_t)address, sizeof *out);
    return 1;
}

static uint64_t ptr_addr(const VkExec *ex, int st, const GfxShaderRes *r) {
    uint64_t address;
    ptr_addr_checked(ex, st, r, &address);
    return address;
}
'''+s[old_end:]
 s=once(s,'''    if (r->ptr) up.addr = ptr_addr(ex, st, r), b = &up;   // size 0: up to the end of the backing
    else b = ssbo_direct_checked(ex, st, r, &ubo, &up, &uniform_refused);''','''    if (r->ptr) {
        uniform_refused = !ptr_addr_checked(ex, st, r, &up.addr);
        b = &up; // size zero covers the remaining storage backing
    } else b = ssbo_direct_checked(ex, st, r, &ubo, &up, &uniform_refused);''')
 return s

def replay(s):
 a='    vk_exec_draw_prepared_stats_flush(ex);\n    x_cur = NULL;'
 return once(s,a,'''    vk_exec_draw_prepared_stats_flush(ex);
    vk_exec_draw_update_history_end(ex->fence);
    x_cur = NULL;''')

edit('runtime/vk_exec.h',header)
edit('runtime/vk_exec_draw.c',draw)
edit('runtime/vk_exec.c',replay)
(stage/'inline-history.patch').write_bytes(''.join(patch).encode())
