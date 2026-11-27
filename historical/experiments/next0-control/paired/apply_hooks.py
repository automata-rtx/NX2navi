"""Create capture-only replay overlays from the recorded source identities."""

import argparse
import hashlib
import json
import re
import subprocess
from pathlib import Path


HERE = Path(__file__).resolve().parent
REPO = HERE.parents[3]
NEXT0 = "00be9eb412e99299a4ee6258791c433488227116"
WIP27 = REPO / "build/triforce-match/resource-lookup/objects/overlay.json"

SCOPES = '''#include "paired_guest_probe.h"
typedef struct { uint64_t start; unsigned stage; } PairedScope;
static void paired_scope_end(PairedScope *scope) {
    if (scope->start) pg_stop(scope->start, scope->stage);
    scope->start = 0;
}
#define PG_SCOPE(name, stage) PairedScope name __attribute__((cleanup(paired_scope_end))) = {pg_start(), stage}
#define PG_END(name) paired_scope_end(&(name))
'''


def once(source: str, old: str, new: str) -> str:
    if source.count(old) != 1:
        raise ValueError(f"Expected exactly one source anchor: {old!r}")
    return source.replace(old, new, 1)


def section(source: str, start: str, end: str, transform) -> str:
    begin = source.index(start)
    finish = source.index(end, begin + len(start))
    return source[:begin] + transform(source[begin:finish]) + source[finish:]


def before(source: str, anchor: str, code: str) -> str:
    return once(source, anchor, code + anchor)


def after(source: str, anchor: str, code: str) -> str:
    return once(source, anchor, anchor + code)


def scope(source: str, anchor: str, name: str, stage: str, indent: str) -> str:
    return before(source, anchor, f"{indent}PG_SCOPE({name}, {stage});\n")


def around(source: str, text: str, name: str, stage: str, indent: str) -> str:
    return once(source, text, f"{indent}const uint64_t {name} = pg_start();\n{text}\n"
                f"{indent}pg_stop({name}, {stage});")


def replay(source: str, wip: bool) -> str:
    source = after(source, '#include "vk_exec.h"\n',
                   '#define PAIRED_GUEST_PROBE_IMPLEMENTATION\n' + SCOPES +
                   '#include "paired_guest_walk.h"\n')
    source = after(source, 'struct Group {\n', '    unsigned paired_handle_index;\n')

    def owner(walk: str) -> str:
        anchor = '        default: {\n' if wip else '        default:\n'
        code = '            const uint32_t paired_context = paired_enter(h, evo_in ? 0 : paired_handle_index, PG_OWNER);\n'
        if wip:
            code += '            if (NR.tail) pg_draw_group(PG_NAMED_GROUP);\n'
        walk = once(walk, anchor, '        default: {\n' + code)
        original = '            if (step) exec_step_run(ex, &plan, step);\n            else op_one(ex, h);'
        if wip:
            walk = around(walk, original, 'paired_exec', 'PG_EXEC', '            ')
            walk = around(walk, '            ROUTE_STAGE(route_declare, ROUTE_DECLARE);\n'
                          '            void *effect = resource_declare(ex, h, step ? step->ops : 1, step && step->opcode == NVN_EXEC_STATE);\n'
                          '            void *previous_effect = vk_exec_effects_enter(effect);\n'
                          '            ROUTE_END(route_declare);', 'paired_declare', 'PG_DECLARE', '            ')
            walk = around(walk, '            ROUTE_STAGE(route_retire, ROUTE_RETIRE);\n'
                          '            vk_exec_effects_recorded(effect,0);\n'
                          '            vk_exec_effects_leave(previous_effect);\n'
                          '            vk_exec_effects_release(effect);', 'paired_retire', 'PG_RETIRE', '            ')
            walk = around(walk, '                const int progressed = vk_exec_descriptor_prefix(ex, vk_exec_resource_position(), &point);\n'
                          '                vk_exec_draw_prefix_ready(ex, point);', 'paired_prefix', 'PG_PREFIX', '                ')
        else:
            walk = around(walk, '    ' + original.replace('\n', '\n    '), 'paired_exec', 'PG_EXEC', '                ')
            walk = once(walk, '            } else if (step) exec_step_run(ex, &plan, step);\n            else op_one(ex, h);',
                        '            } else {\n'
                        '                const uint64_t paired_exec = pg_start();\n'
                        '                if (step) exec_step_run(ex, &plan, step);\n'
                        '                else op_one(ex, h);\n'
                        '                pg_stop(paired_exec, PG_EXEC);\n'
                        '            }')
        stop = '            break;\n        }\n        }' if wip else '            break;\n        }\n        if (vk_exec_signalled'
        replacement = '            pg_leave(paired_context);\n            break;\n        }\n        }'
        if not wip:
            replacement += '\n        if (vk_exec_signalled'
        walk = once(walk, stop, replacement)
        return before(walk, '                vk_exec_pass_end(ex);\n                return h;',
                      '                pg_boundary(PG_PARKED, ex->fence);\n')

    source = section(source, 'static const op_hdr *walk(VkExec *ex, const op_hdr *h, int depth, uint64_t owner) {',
                     '// The replay records on the thread', owner)

    def worker(chunk: str) -> str:
        chunk = after(chunk, '        rw_op = o;\n',
                      '        const uint32_t paired_context = paired_enter(o, g->paired_handle_index,\n'
                      '            pool == RW.n ? PG_OWNER_HELP : PG_WORKER);\n'
                      '        pg_draw_group(PG_ORDINARY_GROUP);\n')
        chunk = around(chunk, '        if (step) exec_step_run(ex, &c->plan, step);\n        else op_one(ex, o);',
                       'paired_exec', 'PG_EXEC', '        ')
        chunk = after(chunk, '        if (vk_texture_deferred_take()) {   // a lookup would have made or taken back a texture entry: in turn, again\n',
                      '            pg_retry();\n            PG_SCOPE(paired_retry, PG_RETRY);\n')
        return before(chunk, '        if (step) k += step->ops, o = (const op_hdr *)(c->plan.commands + step->end);\n',
                      '        pg_leave(paired_context);\n')

    source = section(source, 'static void chunk_record(Chunk *c, int pool) {', '    RP_END(rp_chunk_body);', worker)
    source = after(source, 'static void op_again(VkExec *ex, const op_hdr *h) {\n',
                   '    pg_retry();\n    PG_SCOPE(paired_retry, PG_RETRY);\n')

    def group(body: str) -> str:
        body = after(body, '    Group *g = &GQ[(Q.out + 1) % LIVE_GROUPS];\n',
                     '    g->paired_handle_index = evo_in ? 0 : paired_handle_index;\n'
                     '    const uint64_t paired_front = pg_start();\n')
        body = before(body, '    __atomic_store_n(&Q.put, Q.put + (uint64_t)nc, __ATOMIC_SEQ_CST);\n',
                      '    pg_stop(paired_front, PG_GROUP_FRONT);\n'
                      '    pg_boundary(PG_GROUP_READY, ex->fence);\n')
        if wip:
            body = around(body, '        resource_group_append(g, ex, o, 1, 0);',
                          'paired_group_declare', 'PG_DECLARE', '        ')
        return body

    source = section(source, 'static const op_hdr *group_start(VkExec *ex,',
                     'static const op_hdr *walk(VkExec *ex, const op_hdr *h, int depth, uint64_t owner) {', group)
    source = after(source, 'static void group_wait(int why, int help) {\n', '    PG_SCOPE(paired_join, PG_WORKER_JOIN);\n')
    source = after(source, '    vkCmdBeginRendering(ex->cb, &ri);\n', '    pg_boundary(PG_PASS_BEGIN, ex->fence);\n')
    source = after(source, '    vkCmdEndRendering(ex->cb);\n', '    pg_boundary(PG_PASS_END, ex->fence);\n')
    if wip:
        source = after(source, '    const int was_in_pass = ex->in_pass || x_named_resume_pass == ex;\n',
                       '    if (was_in_pass) pg_boundary(PG_PASS_SPLIT, ex->fence);\n')
        source = around(source, '        while (!__atomic_load_n(&job->done, __ATOMIC_ACQUIRE)) plat_pause();',
                        'paired_named_join', 'PG_WORKER_JOIN', '        ')
    else:
        source = before(source, '    if (ex->in_pass) vk_exec_pass_end(ex), n_pass_splits++;',
                        '    if (ex->in_pass) pg_boundary(PG_PASS_SPLIT, ex->fence);\n')

    def leader(body: str) -> str:
        if wip:
            body = after(body, '    for (const op_hdr *o = h; o != after; o = nvn_op_next(o)) {\n',
                         '        const uint32_t paired_context = paired_enter(o, paired_handle_index, PG_OWNER);\n')
            body = around(body, '        op_one(ex, o);', 'paired_exec', 'PG_EXEC', '        ')
            return before(body, '        ex->resource_op = 0;', '        pg_leave(paired_context);\n')
        return once(body, '    for (const op_hdr *o = h; o != after; o = nvn_op_next(o)) op_one(ex, o);',
                    '    for (const op_hdr *o = h; o != after; o = nvn_op_next(o)) {\n'
                    '        const uint32_t paired_context = paired_enter(o, paired_handle_index, PG_OWNER);\n'
                    '        const uint64_t paired_exec = pg_start();\n'
                    '        op_one(ex, o);\n'
                    '        pg_stop(paired_exec, PG_EXEC);\n'
                    '        pg_leave(paired_context);\n    }')

    source = section(source, 'static const op_hdr *pool_leader_run(', 'static int group_chunks(', leader)

    def submit(body: str) -> str:
        body = after(body, '    if (!x_ready) state_reset(ex), vk_dump_init(), x_ready = 1;\n',
                     '    pg_submit_begin(fence, __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED), frame_step_world_us());\n'
                     '    const int paired_registered = paired_register(fence, handles, n);\n')
        body = after(body, '    if (evo && evq[slot].head) {   // the queue waits: this submission lines up behind it\n',
                     '        if (n) pg_boundary(PG_PARKED, fence);\n')
        body = after(body, '            AH.i = i;\n',
                     '            paired_handle_index = paired_registered ? (unsigned)i + 1 : 0;\n')
        body = after(body, '            const op_hdr *stop = walk(ex, nvn_op_first(handles[i]), 0, handles[i]);\n',
                     '            paired_handle_index = 0;\n')
        return before(body, '    return ex->recorded - part_start;',
                      '    pg_boundary(PG_REC_RETURN, fence);\n    pg_submit_end(fence);\n'
                      '    pg_flush_due(frame_step_world_us());\n')

    begin = source.index('int vk_exec_record(VkCommandBuffer cb, const uint64_t *handles, int n, uint64_t fence) {')
    end = source.index('\n}', source.index('    return ex->recorded - part_start;', begin))
    return source[:begin] + submit(source[begin:end]) + source[end:]


def sync(source: str, wip: bool) -> str:
    source = after(source, '#include "vk.h"\n', '#include "paired_guest_probe.h"\n')
    source = after(source, 'static uint64_t tl_held_ready[HOLD_CAP];\n', 'static uint64_t pg_held_fence[HOLD_CAP];\n')
    anchor = '    VkResult r = lost_at_due() ? VK_ERROR_DEVICE_LOST : vkQueueSubmit2(c->gfx_queue, (uint32_t)H.n, H.si, VK_NULL_HANDLE);\n'
    source = before(source, anchor, '    const uint64_t pg_issued_at = kern_now_ns();\n')
    source = after(source, anchor, '    const uint64_t pg_returned_at = kern_now_ns();\n'
                   '    if (r == VK_SUCCESS) for (int j = 0; j < H.n; j++) {\n'
                   '        pg_boundary_at(PG_HOST_SUBMIT, pg_held_fence[j], pg_issued_at);\n'
                   '        pg_boundary_at(PG_HOST_SUBMIT_RETURN, pg_held_fence[j], pg_returned_at);\n'
                   '    }\n')
    source = after(source, '    tl_held_ready[i] = tl_ready_current;\n', '    pg_held_fence[i] = cur_fence;\n')
    if wip:
        anchor = '    VkResult result = ROUTE_CALL(ROUTE_SUBMIT, vkQueueSubmit2(c->gfx_queue, 1, &submit, VK_NULL_HANDLE));\n'
        source = before(source, anchor, '    const uint64_t pg_prefix_start = kern_now_ns();\n')
        source = after(source, anchor, '    if (result == VK_SUCCESS) {\n'
                       '        pg_boundary_at(PG_PREFIX_SPLIT, cur_fence, pg_prefix_start);\n'
                       '        pg_boundary_at(PG_HOST_SUBMIT, cur_fence, pg_prefix_start);\n'
                       '        pg_boundary(PG_HOST_SUBMIT_RETURN, cur_fence);\n'
                       '    }\n')
    return source


def draw(source: str, wip: bool) -> str:
    source = after(source, '#include "vk.h"\n', SCOPES)
    start = 'static int prepare_draw_ex(VkExec *ex, int prim, int32_t count, int restart, int mesh, int direct_mesh) {\n'
    source = before(source, start, '#include "paired_guest_tags.h"\n\n')
    source = after(source, start, '    PG_SCOPE(paired_draw_prep, PG_DRAW_PREP);\n')
    def draw_end(body: str) -> str:
        return before(body, '    return 1;\n}', '    PG_END(paired_state);\n    PG_END(paired_draw_prep);\n'
                      '    paired_success_tags(ex, vst, has_fs, has_ts);\n')

    bind_start = 'static void bind_resources(VkExec *ex, const VkPipeInfo *info'
    bind = source.index(bind_start)
    bind_body = source.index('{\n', bind) + 2
    source = source[:bind_body] + '    PG_SCOPE(paired_bind, PG_DRAW_BIND);\n' + source[bind_body:]
    source = before(source, '        same = bind_sig(ex, info);', '        PG_SCOPE(paired_proof, PG_DRAW_REUSE);\n')
    after_proof = ('        if (same && !binding_images_current(ex, info)) same = 0;\n' if wip else
                   '        same = bind_sig(ex, info);\n')
    source = after(source, after_proof, '        PG_END(paired_proof);\n')
    if wip:
        source = after(source, '    PC_TIME(cx, PCT_LOOKUP, prep_lookup_start);\n',
                       '    if (pg_current_draw()) {\n'
                       '        uint64_t binding_identity = (uint64_t)(uintptr_t)compiled ^\n'
                       '            nvn_texture_pool_publication_token(ex->tex_pool) * 0x9e3779b97f4a7c15ull;\n'
                       '        binding_identity ^= (uint64_t)vk_texture_slots_gen() << 32 | vk_sampler_gen();\n'
                       '        binding_identity ^= rc_registry_authority_epoch(rc_registry_runtime()) * 0xbf58476d1ce4e5b9ull;\n'
                       '        binding_identity ^= (uint64_t)ex->tex_serial << 32 | ex->dirty;\n'
                       '        for (unsigned i = 0; i < VK_BR_GROUPS; i++)\n'
                       '            binding_identity = (binding_identity ^ cx->prep_dirty[i]) * 1099511628211ull;\n'
                       '        pg_binding(0, binding_identity);\n'
                       '    }\n')
        source = before(source, '        PG_SCOPE(paired_proof, PG_DRAW_REUSE);\n',
                        '        pg_binding(PG_BIND_MEMO_ATTEMPT, 0);\n')
        source = after(source, '            if (effect_current) effect_current->reused_resolved_packet = 1;\n',
                       '            pg_binding(PG_BIND_MEMO_HIT, 0);\n')
        source = before(source, '    int stable_draw = 0;\n', '    const uint64_t paired_resolve = pg_start();\n')
        source = once(source, '            if (!stable_draw)\n                prepared_resolve(ex, prepared, prep_mode == 2, gfx);',
                      '            if (!stable_draw) {\n'
                      '                pg_binding(PG_BIND_PREP_RESOLVE, 0);\n'
                      '                prepared_resolve(ex, prepared, prep_mode == 2, gfx);\n'
                      '            } else pg_binding(PG_BIND_PREP_HIT, 0);')
        source = after(source, '    } else for (uint32_t s = 0, i0 = 0; s < n_sets; s++) {\n',
                       '        if (!s) pg_binding(PG_BIND_LIVE_RESOLVE, 0);\n')
        source = before(source, '    cx->pb_e = NULL;\n    if (plane_sample_gate_changed(ex, info, &plane_gate)) {',
                        '    pg_stop(paired_resolve, PG_DRAW_RESOLVE);\n')
        for name in ['target', 'shader', 'pipeline', 'state', 'desc', 'pool']:
            stage = {'desc': 'DESCRIPTOR'}.get(name, name.upper())
            pattern = rf'(?m)^( +)ROUTE_STAGE\(route_{name}, ROUTE_[A-Z_]+\);$'
            source = re.sub(pattern, rf'\1PG_SCOPE(paired_{name}, PG_DRAW_{stage});\n\g<0>', source)
            source = re.sub(rf'(?m)^( +)ROUTE_END\(route_{name}\);$', rf'\g<0>\n\1PG_END(paired_{name});', source)
    else:
        for name in ('target', 'shader', 'pipeline', 'state'):
            source = scope(source, f'    RWT_STAGE(work_{name}, RWT_STAGE_{name.upper()});', f'paired_{name}',
                           f'PG_DRAW_{name.upper()}', '    ') if source.count(f'    RWT_STAGE(work_{name}, RWT_STAGE_{name.upper()});') == 1 else source
        def old_stages(body: str) -> str:
            for name in ('target', 'shader', 'pipeline', 'state'):
                stmt = f'    RWT_STAGE(work_{name}, RWT_STAGE_{name.upper()});'
                if f'PG_SCOPE(paired_{name}' not in body:
                    body = scope(body, stmt, f'paired_{name}', f'PG_DRAW_{name.upper()}', '    ')
                if name != 'state':
                    body = after(body, f'    RWT_STAGE_END(work_{name});', f'\n    PG_END(paired_{name});')
            return body
        source = section(source, start, 'static int prepare_draw(VkExec *ex,', old_stages)
    return section(source, start, 'static int prepare_draw(VkExec *ex,', draw_end)


def rec(source: str, wip: bool) -> str:
    source = after(source, '#include "vk.h"\n', '#include "paired_guest_probe.h"\n')
    # Count the request at the Vulkan recorder entry. Named draws count only when their packet executes.
    name_check = '(R_##name == R_Draw || R_##name == R_DrawIndexed || R_##name == R_DrawIndexedIndirect || R_##name == R_DrawIndirect)'
    if wip:
        name_check = 'named_record_is_draw(R_##name) && (!named_tape || named_tape->cb != cb)'
    pattern = r'(#define FIXED\(name[^\n]*\n[^\n]*\n[^\n]*void rc_vkCmd##name params \{[^\n]*\n)'
    source, changes = re.subn(pattern, lambda match: match[0] +
                              f'        const int paired_issue = {name_check} && pg_current_draw(); \\\n'
                              '        if (paired_issue) pg_issue(1); \\\n', source, count=1)
    if changes != 1:
        raise ValueError('FIXED draw wrappers not found')
    source, changes = re.subn(r'(?m)^(        )if \(!OWNED\(cb\)\) \{ vkCmd##name call_args; return; \}[^\n]*\\$',
                             lambda match: '        if (!OWNED(cb)) { \\\n'
                             '            const uint64_t paired_start = paired_issue ? pg_start() : 0; \\\n'
                             '            vkCmd##name call_args; \\\n'
                             '            pg_stop(paired_start, PG_DRAW_ISSUE); \\\n'
                             '            return; \\\n'
                             '        } \\', source, count=1)
    if changes != 1:
        raise ValueError('FIXED immediate draw wrapper not found')
    for name in ('rec_draw_mesh', 'rec_draw_mesh_ind'):
        pattern = rf'(void {name}\([^{{]*\{{\n)'
        condition = 'if (!named_tape || named_tape->cb != cb) ' if wip else ''
        source, changes = re.subn(pattern, rf'\g<0>    {condition}pg_issue(1);\n', source, count=1)
        if changes != 1:
            raise ValueError(f'{name} wrapper not found')
        def mesh_duration(body: str) -> str:
            return re.sub(r'if \(!OWNED\(cb\)\) \{ (fn\([^;]+\);) return; \}',
                          'if (!OWNED(cb)) {\n'
                          '        const uint64_t paired_start = pg_current_draw() ? pg_start() : 0;\n'
                          r'        \1' '\n'
                          '        pg_stop(paired_start, PG_DRAW_ISSUE);\n'
                          '        return;\n    }', body, count=1)
        source = section(source, f'void {name}(', '\n}', mesh_duration)
    if not wip:
        return source
    source = after(source, '#define NAMED_RECORD_INDIRECT (1u << 16)\n',
                   '_Static_assert(R_DrawIndirect < 256, "paired tape op fits in eight bits");\n')
    source = once(source, 'static void named_record_flush(VkNamedRecordTape *tape, uint64_t *draws, uint64_t *indirect) {',
                  'static void named_record_flush(VkNamedRecordTape *tape, uint64_t *draws, uint64_t *indirect, unsigned lane) {')
    source = once(source, '            const uint32_t op = (uint32_t)(w & 0xffff);\n'
                  '            exec_packet(tape->cb, op, &p->words[at + 1]);',
                  '            const uint32_t op = (uint32_t)(w & 0xff);\n'
                  '            const uint32_t draw_id = (uint32_t)((w >> 8) & 0xff) | (uint32_t)((w >> 17) & 0xfff) << 8;\n'
                  '            if (draw_id) {\n'
                  '                const uint32_t previous = pg_context_only(draw_id, lane);\n'
                  '                pg_issue(1);\n'
                  '                const uint64_t paired_issue = pg_start();\n'
                  '                exec_packet(tape->cb, op, &p->words[at + 1]);\n'
                  '                pg_stop(paired_issue, PG_DRAW_ISSUE);\n'
                  '                pg_leave(previous);\n'
                  '            } else exec_packet(tape->cb, op, &p->words[at + 1]);')
    source = once(source, '    named_record_flush(tape, draws, indirect);',
                  '    named_record_flush(tape, draws, indirect, PG_NAMED_WORKER);')
    source = once(source, '    named_record_flush(named_tape, &draws, &indirect);',
                  '    named_record_flush(named_tape, &draws, &indirect, PG_OWNER);')
    return once(source, '    if (named_record_is_draw(op)) tape->last_draw = dst;\n    return dst + 1;',
                '    if (named_record_is_draw(op)) {\n'
                '        tape->last_draw = dst;\n'
                '        const uint64_t paired_draw = pg_current_draw();\n'
                '        if (paired_draw > 0xfffffu) rt_fatal("paired tape draw ID overflow");\n'
                '        *dst |= (paired_draw & 0xff) << 8 | (paired_draw >> 8) << 17;\n'
                '    }\n    return dst + 1;')


PATCHERS = {'vk_exec.c': replay, 'vk_exec_draw.c': draw, 'vk_sync.c': sync, 'vk_rec.c': rec}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('arm', choices=('next0', 'wip27'))
    args = parser.parse_args()
    wip = args.arm == 'wip27'
    overlays = {Path(item['name']).name: Path(item['external-contents'])
                for item in json.loads(WIP27.read_text(encoding='utf-8'))['roots']
                if item['name'].replace('\\', '/').rsplit('/', 2)[-2] == 'runtime'} if wip else {}
    transformed = {}
    manifest = {}
    for filename, patch in PATCHERS.items():
        if wip:
            original = overlays[filename].read_bytes()
        else:
            original = subprocess.check_output(['git', 'show', f'{NEXT0}:runtime/{filename}'], cwd=REPO)
        manifest[filename] = hashlib.sha256(original).hexdigest()
        transformed[filename] = patch(original.decode().replace('\r\n', '\n'), wip)
    transformed['paired_guest_walk.h'] = (HERE / 'paired_guest_walk.h').read_text(encoding='utf-8')
    transformed['paired_guest_tags.h'] = (HERE / 'paired_guest_tags.h').read_text(encoding='utf-8')
    dest = HERE / 'source' / args.arm / 'runtime'
    dest.mkdir(parents=True, exist_ok=True)
    for filename, content in transformed.items():
        (dest / filename).write_text(content, encoding='utf-8', newline='\n')
    (dest.parent / 'hook-inputs.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')


if __name__ == '__main__':
    main()
