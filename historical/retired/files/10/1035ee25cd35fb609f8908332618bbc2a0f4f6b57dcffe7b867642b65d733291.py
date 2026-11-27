"""Add an opt-in provenance census to the existing writer-capacity snapshot."""

import argparse
import hashlib
import json
from pathlib import Path


def edit(source, old, new):
    if source.count(old) != 1:
        raise ValueError(f"expected one anchor: {old[:130]!r}")
    return source.replace(old, new, 1)


REGISTRY_HEADER = '''enum {
    RC_WRITER_TRACE_VISITED = 1u << 0,
    RC_WRITER_TRACE_ISSUED = 1u << 1,
    RC_WRITER_TRACE_RECORDED = 1u << 2,
    RC_WRITER_TRACE_VISIBLE = 1u << 3,
    RC_WRITER_TRACE_READBACK = 1u << 4,
    RC_WRITER_TRACE_OWNED = 1u << 5,
    RC_WRITER_TRACE_UNTRACKED = 1u << 6,
    RC_WRITER_TRACE_MIXED = 1u << 7,
    RC_WRITER_TRACE_DISPOSITION = 1u << 8,
    RC_WRITER_TRACE_RELEASED = 1u << 9,
    RC_WRITER_TRACE_PREFIX = 1u << 10,
    RC_WRITER_TRACE_EXACT_COMMAND = 1u << 11,
};
enum {
    RC_WRITER_DECLARE_SERIAL = 1,
    RC_WRITER_DECLARE_FRONT,
    RC_WRITER_DECLARE_LEADER,
};
int rc_registry_raw_census_enabled(const RcRegistry *);
RcRegistryResult rc_registry_write_begin_command(RcRegistry *, RcSourceRange, RcRegistryWriterKind,
    RcRegistryPosition, uint32_t opcode, uint32_t route, RcRegistryWrite *);
void rc_registry_raw_census_note(RcRegistry *, RcRegistryWrite, uint32_t flags, RcRegistryNativeRecording);
void rc_registry_raw_census_checkpoint(RcRegistry *, RcRegistryPosition, uint64_t eligible);

'''


REPORT = '''enum { RAW_CENSUS_GROUPS = 64, RAW_CENSUS_REPORTS = 12 };
typedef struct {
    uint32_t count, registry_handed, other_scenes;
    uint16_t opcode, route, flags;
    uint64_t first_ordinal, last_ordinal, first_part, last_part, first_command, last_command;
} RawCensusGroup;

static void raw_census_report(RcRegistry *r, const char *cause, RcRegistryPosition observed, uint64_t eligible) {
    if (!r->raw_census) return;
    RawCensusGroup groups[RAW_CENSUS_GROUPS] = {0};
    uint32_t used = 0, unknown = 0, overflow = 0, total = 0;
    for (uint32_t i = 1; i <= r->capacity.writers; ++i) {
        const Writer *w = &r->writers[i];
        if (w->state != WRITE_PENDING || w->guard || w->kind != RC_REGISTRY_BUFFER ||
            w->interval.range.backing != RC_GUEST_COMPATIBILITY_BACKING) continue;
        total++;
        const RawWriterCensus *note = &r->raw_census[i];
        if (note->id != w->id) {
            unknown++;
            continue;
        }
        uint32_t slot = 0;
        while (slot < used && (groups[slot].opcode != note->opcode || groups[slot].route != note->route ||
               groups[slot].flags != note->flags)) ++slot;
        if (slot == RAW_CENSUS_GROUPS) {
            overflow++;
            continue;
        }
        RawCensusGroup *group = &groups[slot];
        if (slot == used) {
            ++used;
            group->opcode = note->opcode;
            group->route = note->route;
            group->flags = note->flags;
        }
        group->count++;
        group->registry_handed += rc_registry_position_valid(r->handed) &&
                                  rc_registry_position_compare(w->position, r->handed) <= 0;
        if (w->position.scene != observed.scene) {
            group->other_scenes++;
            continue;
        }
        if (!group->first_ordinal || w->position.ordinal < group->first_ordinal) {
            group->first_ordinal = w->position.ordinal;
            group->first_part = note->recording.part;
            group->first_command = note->recording.command;
        }
        if (w->position.ordinal > group->last_ordinal) {
            group->last_ordinal = w->position.ordinal;
            group->last_part = note->recording.part;
            group->last_command = note->recording.command;
        }
    }
    rt_log("resource-core raw-writer-census cause=%s scene=%llu cut=%llu "
           "registry_handed_scene=%llu registry_handed_cut=%llu active=%u raw_pending=%u "
           "eligible=%llu eligible_sampled=%u unclassified=%u overflow=%u", cause,
           (unsigned long long)observed.scene, (unsigned long long)observed.ordinal,
           (unsigned long long)r->handed.scene, (unsigned long long)r->handed.ordinal,
           r->stats.writers, total, (unsigned long long)(eligible == UINT64_MAX ? 0 : eligible),
           eligible != UINT64_MAX, unknown, overflow);
    for (uint32_t i = 0; i < RAW_CENSUS_REPORTS && i < used; ++i) {
        uint32_t best = i;
        for (uint32_t j = i + 1; j < used; ++j) if (groups[j].count > groups[best].count) best = j;
        RawCensusGroup group = groups[best];
        groups[best] = groups[i];
        rt_log("resource-core raw-writer-group cause=%s scene=%llu opcode=%u route=%u flags=%#x "
               "count=%u at_or_before_registry_handoff=%u other_scenes=%u "
               "first=%llu last=%llu first_part=%llu last_part=%llu first_cb=%llx last_cb=%llx",
               cause, (unsigned long long)observed.scene, group.opcode, group.route, group.flags,
               group.count, group.registry_handed, group.other_scenes,
               (unsigned long long)group.first_ordinal, (unsigned long long)group.last_ordinal,
               (unsigned long long)group.first_part, (unsigned long long)group.last_part,
               (unsigned long long)group.first_command, (unsigned long long)group.last_command);
    }
}

'''


def registry(source):
    source = edit(source, 'struct RcRegistry {', '''typedef struct {
    uint64_t id;
    RcRegistryNativeRecording recording;
    uint16_t opcode, route, flags;
} RawWriterCensus;

struct RcRegistry {''')
    source = edit(source, '    int writer_census_logged;', '''    int writer_census_logged;
    RawWriterCensus *raw_census;
    uint64_t raw_census_scene;
    uint32_t raw_census_checkpoints;''')
    source = edit(source, '    free(r->keys); free(r->scratch); free(r);', '''#ifndef RC_REGISTRY_SINGLE_THREADED
    free(r->raw_census);
#endif
    free(r->keys); free(r->scratch); free(r);''')
    source = edit(source, '    runtime_registry = rc_registry_create((RcRegistryConfig){32768, 8192, 256});', '''    runtime_registry = rc_registry_create((RcRegistryConfig){32768, 8192, 256});
    const char *observe = getenv("NX2NAVI_AREA_RAW_CENSUS");
    if (runtime_registry && observe && *observe == '1')
        runtime_registry->raw_census = calloc((size_t)runtime_registry->capacity.writers + 1,
                                              sizeof *runtime_registry->raw_census);''')
    anchor = 'static void writer_census(RcRegistry *r, const char *reason, uint32_t needed, uintptr_t origin) {\n    if (r != runtime_registry'
    source = edit(source, anchor, REPORT + anchor)
    source = edit(source, '    r->writer_census_logged = 1;', '''    r->writer_census_logged = 1;
    raw_census_report(r, reason, r->declared, UINT64_MAX);''')
    anchor = 'static RcRegistryResult write_group_space('
    source = edit(source, anchor, '''int rc_registry_raw_census_enabled(const RcRegistry *r) {
#ifndef RC_REGISTRY_SINGLE_THREADED
    return r && r->raw_census;
#else
    (void)r;
    return 0;
#endif
}

RcRegistryResult rc_registry_write_begin_command(RcRegistry *r, RcSourceRange range, RcRegistryWriterKind kind,
    RcRegistryPosition position, uint32_t opcode, uint32_t route, RcRegistryWrite *out) {
#ifndef RC_REGISTRY_SINGLE_THREADED
    if (!r || !r->raw_census || !out || !rc_registry_position_valid(position))
        return rc_registry_write_begin_at(r, range, kind, position, out);
    *out = (RcRegistryWrite){0};
    lock_registry(r);
    RcRegistryResult result = write_begin_locked(r, range, kind, position, out,
                                                  (uintptr_t)__builtin_return_address(0));
    if (result == RC_REGISTRY_OK)
        r->raw_census[out->index] = (RawWriterCensus){.id = out->id, .opcode = opcode, .route = route};
    unlock_registry(r);
    return result;
#else
    (void)opcode;
    (void)route;
    return rc_registry_write_begin_at(r, range, kind, position, out);
#endif
}

void rc_registry_raw_census_note(RcRegistry *r, RcRegistryWrite ticket, uint32_t flags,
                                 RcRegistryNativeRecording recording) {
#ifndef RC_REGISTRY_SINGLE_THREADED
    if (!r || !r->raw_census || !ticket.id || ticket.index > r->capacity.writers) return;
    lock_registry(r);
    RawWriterCensus *note = &r->raw_census[ticket.index];
    if (note->id == ticket.id && writer_of(r, ticket)) {
        note->flags |= flags;
        if (recording.part) note->recording = recording;
    }
    unlock_registry(r);
#else
    (void)r;
    (void)ticket;
    (void)flags;
    (void)recording;
#endif
}

void rc_registry_raw_census_checkpoint(RcRegistry *r, RcRegistryPosition cut, uint64_t eligible) {
#ifndef RC_REGISTRY_SINGLE_THREADED
    if (!r || !r->raw_census) return;
    lock_registry(r);
    if (r->raw_census_checkpoints < 8 && cut.scene != r->raw_census_scene) {
        r->raw_census_scene = cut.scene;
        r->raw_census_checkpoints++;
        raw_census_report(r, "pressure", cut, eligible);
    }
    unlock_registry(r);
#else
    (void)r;
    (void)cut;
    (void)eligible;
#endif
}

''' + anchor)
    return source


def effects(source):
    source = edit(source, '    uint32_t original_opcode, opaque_reasons, gpa_ranges, origin_world;', '''    uint32_t original_opcode, opaque_reasons, gpa_ranges, origin_world;
    uint16_t census_opcode, census_route;''')
    anchor = 'void resource_effects_add(ResourceCommandEffects *e,'
    source = edit(source, anchor, '''void resource_effects_census_origin(ResourceCommandEffects *e, uint32_t opcode, uint32_t route) {
    if (!rc_registry_raw_census_enabled(rc_registry_runtime())) return;
    e->census_opcode = opcode;
    e->census_route = route;
}

''' + anchor)
    source = edit(source, '        else rc_registry_write_begin_at(rc_registry_runtime(),effect,kind,e->position,&c->ticket);', '''        else if (e->census_route && kind == RC_REGISTRY_BUFFER)
            rc_registry_write_begin_command(rc_registry_runtime(), effect, kind, e->position,
                                            e->census_opcode, e->census_route, &c->ticket);
        else rc_registry_write_begin_at(rc_registry_runtime(),effect,kind,e->position,&c->ticket);''')
    anchor = 'static void detach_buffer_prefix_claims(ResourceCommandEffects *e) {'
    source = edit(source, anchor, '''static void raw_census_note_claim(ResourceCommandEffects *e, EffectClaim *claim, uint32_t state) {
    if (claim->kind != RC_REGISTRY_BUFFER || claim->descriptor.mapping || !claim->ticket.id) return;
    uint32_t flags = state;
    if (e->emitted) flags |= RC_WRITER_TRACE_ISSUED;
    if (e->native.untracked) flags |= RC_WRITER_TRACE_UNTRACKED;
    if (e->native.mixed) flags |= RC_WRITER_TRACE_MIXED;
    if (e->native.emissions && !e->native.untracked && !e->native.mixed)
        flags |= RC_WRITER_TRACE_EXACT_COMMAND;
    if (e->dispositions) flags |= RC_WRITER_TRACE_DISPOSITION;
    for (const EffectActual *a = claim->actual; a; a = a->next) {
        if (a->recorded) flags |= RC_WRITER_TRACE_RECORDED;
        if (a->recorded && a->visible) flags |= RC_WRITER_TRACE_VISIBLE;
        if (a->recorded && a->owned) flags |= RC_WRITER_TRACE_OWNED;
        if (a->raw_readback.owner) flags |= RC_WRITER_TRACE_READBACK;
    }
    rc_registry_raw_census_note(rc_registry_runtime(), claim->ticket, flags, e->native.recording);
}

void resource_effects_census_recorded(ResourceCommandEffects *e) {
    if (e->census_route) for (EffectClaim *claim = e->claims; claim; claim = claim->next)
        raw_census_note_claim(e, claim, RC_WRITER_TRACE_VISITED);
}

''' + anchor)
    source = edit(source, '        *link = claim->next;\n        claim->next = NULL;', '''        if (e->census_route)
            raw_census_note_claim(e, claim, RC_WRITER_TRACE_RELEASED | RC_WRITER_TRACE_PREFIX);
        *link = claim->next;
        claim->next = NULL;''')
    return edit(source, '        int needs_completion=claim_needs_completion(c,e->position);\n        opaque_recorded', '''        if (e->census_route) raw_census_note_claim(e, c, RC_WRITER_TRACE_RELEASED);
        int needs_completion=claim_needs_completion(c,e->position);
        opaque_recorded''')


def draw(source):
    source = edit(source, 'const void *payload,RcRegistryPosition position) {\n    int graphics',
                  'const void *payload,RcRegistryPosition position, uint32_t census_route) {\n    int graphics')
    source = edit(source, '    d->position=position;d->opcode=opcode;d->commands=resource_effects_create(position);',
                  '    d->position=position;d->opcode=opcode;d->commands=resource_effects_create(position);\n'
                  '    resource_effects_census_origin(d->commands, opcode, census_route);')
    return edit(source, '    if (d == effect_current && resource_effects_was_emitted(d->commands))',
                '    resource_effects_census_recorded(d->commands);\n'
                '    if (d == effect_current && resource_effects_was_emitted(d->commands))')


def exec_(source):
    source = edit(source, 'uint32_t count, int state_only) {\n    if (!ex->resource_next)', '''uint32_t count, int state_only,
                              uint32_t census_route) {
    if (!ex->resource_next)''')
    source = edit(source, 'vk_exec_effects_declare(ex, op->op, nvn_op_payload(op), output);',
                  'vk_exec_effects_declare(ex, op->op, nvn_op_payload(op), output, census_route);')
    source = edit(source, 'resource_declare(ex, op, count, state_only);',
                  'resource_declare(ex, op, count, state_only, RC_WRITER_DECLARE_FRONT);')
    source = edit(source, 'resource_declare(ex, o, 1, 0);',
                  'resource_declare(ex, o, 1, 0, RC_WRITER_DECLARE_LEADER);')
    source = edit(source, 'resource_declare(ex, h, step ? step->ops : 1, step && step->opcode == NVN_EXEC_STATE);',
                  'resource_declare(ex, h, step ? step->ops : 1,\n'
                  '                step && step->opcode == NVN_EXEC_STATE, RC_WRITER_DECLARE_SERIAL);')
    return edit(source, '''        if (!ex->resource_op && ex->resource_next && !evo_in &&
            rc_registry_writer_headroom_low(rc_registry_runtime()) &&
            vk_completion_graphics_writes_pending() >= 128)
            vk_exec_writer_prefix(ex);''', '''        if (!ex->resource_op && ex->resource_next && !evo_in &&
            rc_registry_writer_headroom_low(rc_registry_runtime())) {
            const uint64_t eligible = vk_completion_graphics_writes_pending();
            if (rc_registry_raw_census_enabled(rc_registry_runtime()) && frame_step_world_us() >= 0)
                rc_registry_raw_census_checkpoint(rc_registry_runtime(),
                    (RcRegistryPosition){ex->fence, ex->resource_next * 2 + 1}, eligible);
            if (eligible >= 128) vk_exec_writer_prefix(ex);
        }''')


def compose(base, target):
    transforms = {
        'resource_core_registry.c': registry,
        'resource_core_registry.h': lambda s: edit(s, 'int rc_registry_record_opaque_native(',
                                                   REGISTRY_HEADER + 'int rc_registry_record_opaque_native('),
        'resource_command_effects.c': effects,
        'resource_command_effects.h': lambda s: edit(s, 'void resource_effects_add(ResourceCommandEffects',
            'void resource_effects_census_origin(ResourceCommandEffects *, uint32_t opcode, uint32_t route);\n'
            'void resource_effects_census_recorded(ResourceCommandEffects *);\n'
            'void resource_effects_add(ResourceCommandEffects'),
        'vk_exec.c': exec_,
        'vk_exec.h': lambda s: edit(s, 'const void *payload, RcRegistryPosition);',
            'const void *payload, RcRegistryPosition, uint32_t census_route);'),
        'vk_exec_draw.c': draw,
    }
    runtime = target / 'runtime'
    runtime.mkdir(parents=True, exist_ok=True)
    rows = {}
    for name, transform in transforms.items():
        before = (base / name).read_bytes()
        after = transform(before.decode()).encode()
        (runtime / name).write_bytes(after)
        rows[f'runtime/{name}'] = {'before': hashlib.sha256(before).hexdigest(),
                                   'after': hashlib.sha256(after).hexdigest()}
    manifest = {'base': str(base), 'flag': 'NX2NAVI_AREA_RAW_CENSUS=1', 'files': rows}
    (target / 'composition-manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base', type=Path)
    parser.add_argument('target', type=Path)
    args = parser.parse_args()
    compose(args.base, args.target)
