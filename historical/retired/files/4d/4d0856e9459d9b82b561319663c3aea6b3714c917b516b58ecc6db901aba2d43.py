from pathlib import Path
import json
from hashlib import sha256
root=Path('build/resource-core-hybrid-scene-parts')
base=root/'rebase-60e58dbb/lane/runtime'
inherited=root/'inherited-uniforms-on-12c/lane/runtime'
out=root/'lane/runtime'
out.mkdir(parents=True,exist_ok=True)
s={f.name:f.read_text() for f in base.iterdir() if f.is_file()}
def edit(name,old,new):
 assert s[name].count(old)==1, (name,old[:48],s[name].count(old))
 s[name]=s[name].replace(old,new)
E='vk_exec.c'; H='vk_exec.h'; D='vk_exec_draw.c'; U='vk_usnap.c'
part=(inherited/E).read_text()
a='static void snapshot_bindings('
b='int vk_exec_held_ready(void) {'
edit(E,b,part[part.index(a):part.index(b)]+b)
edit(H,'void vk_exec_continuations_cancel(void);','''void vk_exec_continuations_cancel(void);
void vk_exec_snapshot_inherited(void (*collect)(const p_bind_buf *));
void vk_exec_continuation_issued(RcRegistryPosition output, uint32_t opcode);''')
edit(U,'#include "vk.h"','#include "vk.h"\n#include "vk_exec.h"')
edit(U,'''    U.ncol = 0;
    for (int i = 0; i < n; i++)
        if (handles[i]) collect(nvn_op_first(handles[i]), 0);
    RP_VALUE(RPK_REGIONS_IN, U.ncol);''','''    U.ncol = 0;
    // Use inherited bindings at this event-synchronized observation. A queued async request
    // already owns an earlier capture and does not include the later active or paused state.
    if (!gfx_replay_async()) vk_exec_snapshot_inherited(collect_binding);
    for (int i = 0; i < n; i++)
        if (handles[i]) collect(nvn_op_first(handles[i]), 0);
    RP_VALUE(RPK_REGIONS_IN, U.ncol);''')
edit(E,'''    uint64_t since;         // vk_exec_submit_seq when it stopped
    void **pin_leases;''','''    uint64_t since;         // vk_exec_submit_seq when it stopped
    uint64_t id;            // the same retained original suffix across each resume
    void **pin_leases;''')
edit(E,'static int evo_pending;             // continuations held','''static int evo_pending;             // continuations held
static uint64_t cont_next;
static _Thread_local const Cont *recording_continuation;
static _Thread_local uint64_t recording_cursor;
static _Thread_local uint8_t continuation_issued, continuation_event_open;''')
edit(E,'''    c->n = n - from;
    c->since = vk_exec_submit_seq;''','''    c->n = n - from;
    c->since = vk_exec_submit_seq;
    c->id = ++cont_next;
    if (!c->id) rt_fatal("vk: continuation identity exhausted");''')
edit(E,'// Walks the continuation from where it stopped; 1 when it stopped at another wait (c->i, c->at updated), 0 when done.', '''void vk_exec_continuation_issued(RcRegistryPosition output, uint32_t opcode) {
    const Cont *cont = recording_continuation;
    if (opcode != OP_DRAW && opcode != OP_DRAW_IDX && opcode != OP_DRAW_IDX_IND && opcode != OP_DRAW_MESH &&
        opcode != OP_DRAW_MESH_IND && opcode != OP_DISPATCH && opcode != OP_DISPATCH_IND) return;
    if (!cont || continuation_issued || !rt_knob("REPLAY_PART_TRACE", "0")) return;
    const unsigned world = frame_step_world_us() >= 0;
    static unsigned rows[2];
    if (rows[world] >= 24) return;
    rows[world]++;
    continuation_issued = 1;
    unsigned target_holds = 0, inherited_ubo = 0;
    if (cont->has_st) {
        // The active recorder already adopted the parked bindings; its state may include commands
        // between the resumed cursor and this draw. The captured arena still has the original held inputs.
        for (unsigned stage = 0; stage < 8; stage++)
            for (unsigned slot = 0; slot < 18; slot++)
                inherited_ubo += X.ubo[stage][slot].addr && X.ubo[stage][slot].size;
    }
    if (cont->pin_leases[cont->i]) target_holds = 1;
    rt_log("resource-core replay-continuation issued id=%llu parked_submit=%llu resume_submit=%llu "
           "handle_index=%d cursor=%llu retained_record=%u restored_state=%d event_open=%u bound_ubo_slots=%u "
           "snapshot=%llu scene=%llu ordinal=%llu opcode=%u world=%u",
           (unsigned long long)cont->id, (unsigned long long)cont->since, (unsigned long long)vk_exec_submit_seq,
           cont->i, (unsigned long long)recording_cursor, target_holds, cont->has_st, continuation_event_open, inherited_ubo,
           (unsigned long long)vk_usnap_capture(), (unsigned long long)output.scene,
           (unsigned long long)output.ordinal, opcode, world);
}

// Walks the continuation from where it stopped; 1 when it stopped at another wait (c->i, c->at updated), 0 when done.''')
edit(E,'''    if (c->at && !vk_exec_event_met(nvn_op_payload(c->at))) {
        evo_forced++;''','''    const int event_open = c->at && vk_exec_event_met(nvn_op_payload(c->at));
    if (c->at && !event_open) {
        evo_forced++;''')
edit(E,'''        c->at = NULL;
        const op_hdr *stop = walk(ex, from, 0, c->h[c->i]);''','''        c->at = NULL;
        recording_continuation = c;
        recording_cursor = (uint64_t)((const uint8_t *)from - (const uint8_t *)(uintptr_t)c->h[c->i]);
        continuation_issued = 0;
        continuation_event_open = (uint8_t)event_open;
        const op_hdr *stop = walk(ex, from, 0, c->h[c->i]);
        recording_continuation = NULL;''')
edit(D,'''    uint32_t gpa_count;
    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;''','''    uint32_t gpa_count;
    uint64_t gpa_part;
    uint8_t gpa_world;
    int gpa_unknown,gpa_declared,gpa_prepared,gpa_recorded;''')
edit(D,'''    if (d == effect_current && (resource_effects_need_part_disposition(d->commands) ||
        (d->gpa_recorded && d->actual_emissions == 1 && d->opaque_native_command == vk_exec_recording_command()))) {
        const uint64_t part = vk_texture_retain_effect_part(vk_exec_recording_fence());
        if (part && d->actual_emissions == 1 && d->opaque_native_command == vk_exec_recording_command())
            resource_effects_record_opaque_part((RcRegistryNativeRecording){part, d->opaque_native_command});
    }''','''    const int exact_command = d->actual_emissions == 1 && d->opaque_native_command &&
                              d->opaque_native_command == vk_exec_recording_command();
    if (d == effect_current && (resource_effects_need_part_disposition(d->commands) || (d->gpa_recorded && exact_command))) {
        const uint64_t part = vk_texture_retain_effect_part(vk_exec_recording_fence());
        if (part && exact_command) {
            resource_effects_record_opaque_part((RcRegistryNativeRecording){part, d->opaque_native_command});
            if (d->gpa_recorded) {
                d->gpa_part = part;
                if (rt_knob("REPLAY_PART_TRACE", "0")) d->gpa_world = frame_step_world_us() >= 0;
            }
        }
    }
    if (d == effect_current && resource_effects_was_emitted(d->commands))
        vk_exec_continuation_issued(d->position, d->opcode);''')
edit(D,'''static void effect_gpa_completed(void *arg) {
    EffectDeclaration *d=arg;vk_gpa_write_complete(d->gpa,d->position.scene);free(d);
}
static void effect_gpa_canceled(void *arg,int may_have_executed) {
    EffectDeclaration *d=arg;vk_gpa_write_abandon(d->gpa,may_have_executed);free(d);
}''','''static void effect_gpa_trace(const EffectDeclaration *d, const char *disposition) {
    if (!d->gpa_part || !rt_knob("REPLAY_PART_TRACE", "0")) return;
    static uint32_t reported[2];
    if (__atomic_fetch_add(&reported[d->gpa_world], 1, __ATOMIC_RELAXED) >= 24) return;
    rt_log("resource-core replay-effect settled role=gpa scene=%llu ordinal=%llu part=%llu opcode=%u "
           "disposition=%s world=%u",
           (unsigned long long)d->position.scene, (unsigned long long)d->position.ordinal,
           (unsigned long long)d->gpa_part, d->opcode, disposition, d->gpa_world);
}
static void effect_gpa_completed(void *arg) {
    EffectDeclaration *d=arg;
    vk_gpa_write_complete(d->gpa,d->position.scene);
    effect_gpa_trace(d, "completed");
    free(d);
}
static void effect_gpa_canceled(void *arg,int may_have_executed) {
    EffectDeclaration *d=arg;
    vk_gpa_write_abandon(d->gpa,may_have_executed);
    effect_gpa_trace(d, may_have_executed ? "unresolved" : "canceled");
    free(d);
}''')
edit(D,'''    if (d->gpa && d->gpa_recorded)
        resource_effects_own_recorded(commands, d, effect_gpa_completed, effect_gpa_canceled);
    else { if (d->gpa) vk_gpa_write_cancel(d->gpa); free(d); }''','''    if (d->gpa && d->gpa_recorded) {
        if (d->gpa_part) resource_effects_own_recorded(commands, d, effect_gpa_completed, effect_gpa_canceled);
        else vk_completion_add_owned(d->position.scene, effect_gpa_completed, effect_gpa_canceled, d);
    } else {
        if (d->gpa) vk_gpa_write_cancel(d->gpa);
        free(d);
    }''')
import re
for f,pattern in (
 ('resource_command_effects.c',r'(?m)^int resource_effects_unrecorded\(const ResourceCommandEffects \*e\) \{\n.*?^\}\n'),
 ('resource_command_effects.h',r'(?m)^int resource_effects_unrecorded\(const ResourceCommandEffects \*\);\n'),
):
    s[f], count = re.subn(pattern, '', s[f], flags=re.S)
    assert count == 1, (f,count)
paths={}
for name, text in sorted(s.items()):
    f=out/name
    f.write_text(text,encoding='utf-8',newline='')
    paths[f'runtime/{name}']=sha256(f.read_bytes()).hexdigest()
(root/'standalone-inputs.json').write_text(json.dumps({
 'parent_exe_sha256':'60e58dbbf16e7ca52022b628bfac5e01dc862aca375b563f18399ffc38b3ddb1',
 'source_sha256':paths},indent=2)+'\n')
(root/'lane.json').write_text(json.dumps({'files':list(paths),'layout_changes':False},indent=2)+'\n')
print('Standalone replay source staged on exact 60e')

