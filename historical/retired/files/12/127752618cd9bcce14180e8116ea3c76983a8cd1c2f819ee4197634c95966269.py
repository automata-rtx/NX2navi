from pathlib import Path
import difflib

work = Path(__file__).resolve().parent
root = work.parents[1]
paths = ('runtime/resource_core_registry.c', 'runtime/resource_command_effects.c', 'runtime/resource_command_effects.h')
original = {p: (root / p).read_text(encoding='utf-8') for p in paths}
files = original.copy()


def edit(path, old, new):
    assert files[path].count(old) == 1, (path, old[:100])
    files[path] = files[path].replace(old, new, 1)


registry = paths[0]
edit(registry, 'RcRegistryResult rc_registry_write_cancel(RcRegistry *r, RcRegistryWrite ticket) {\n',
     '''static void finish_writer_locked(RcRegistry *r, uint32_t index, int cpu_visible, int notify);

static void cancel_pending_writer(RcRegistry *r, uint32_t index, int may_have_executed) {
    Writer *w = &r->writers[index];
    if (!may_have_executed && w->buffer_phase < BUFFER_PHASE_MAYBE) {
        invalidate_topology(r, w->interval.range);
        free_writer(r, index);
        return;
    }
    // Canceling an unsubmitted tail cannot cancel an earlier native part of that same guest operation.
    int phase_completed = w->buffer_phase == BUFFER_PHASE_DONE;
    w->submission = phase_completed ? w->position.scene : 0;
    w->diagnostic_flags |= phase_completed ? RC_REGISTRY_DIAG_COMPLETED : RC_REGISTRY_DIAG_ABANDONED;
    w->buffer_phase = 0;
    w->phase_address = w->phase_mapping = 0;
    finish_writer_locked(r, index, 0, 1);
}

RcRegistryResult rc_registry_write_cancel(RcRegistry *r, RcRegistryWrite ticket) {
''')
edit(registry, '''    invalidate_topology(r, w->interval.range); free_writer(r, ticket.index);
    unlock_registry(r); return RC_REGISTRY_OK;
}
static RcRegistryResult write_pending_extents''', '''    cancel_pending_writer(r, ticket.index, 0);
    unlock_registry(r); return RC_REGISTRY_OK;
}
static RcRegistryResult write_pending_extents''')
edit(registry, '''        } else {
            invalidate_topology(r, w->interval.range);
            free_writer(r, tickets[i].index);
        }
    }
    unlock_registry(r);
    return result;
}
RcRegistryResult rc_registry_write_submit_extents''', '''        } else cancel_pending_writer(r, tickets[i].index, 0);
    }
    unlock_registry(r);
    return result;
}
RcRegistryResult rc_registry_write_submit_extents''')
edit(registry, '''static void finish_writer_locked(RcRegistry *r, uint32_t index, int cpu_visible, int notify);
RcRegistryResult rc_registry_image_hold_release_extents''', 'RcRegistryResult rc_registry_image_hold_release_extents')
edit(registry, '''    if (!may_have_executed) {
        invalidate_topology(r, w->interval.range);
        free_writer(r, ticket.index);
    } else {
        w->diagnostic_flags |= RC_REGISTRY_DIAG_ABANDONED;
        w->submission = 0;
        finish_writer_locked(r, ticket.index, 0, 1);
    }
    unlock_registry(r); return RC_REGISTRY_OK;
}
RcRegistryResult rc_registry_write_abandon_extents''', '''    cancel_pending_writer(r, ticket.index, may_have_executed);
    unlock_registry(r); return RC_REGISTRY_OK;
}
RcRegistryResult rc_registry_write_abandon_extents''')
edit(registry, '''        Writer *w = &r->writers[tickets[i].index];
        w->diagnostic_flags |= RC_REGISTRY_DIAG_ABANDONED;
        w->submission = 0;
        finish_writer_locked(r, tickets[i].index, 0, 1);
    }
    unlock_registry(r);
    return result;
}
RcRegistryResult rc_registry_write_guard_accumulate''', '''        cancel_pending_writer(r, tickets[i].index, 1);
    }
    unlock_registry(r);
    return result;
}
RcRegistryResult rc_registry_write_guard_accumulate''')

effects = paths[1]
edit(effects, 'RcRegistryWriterKind kind,uint64_t pinned_image) {\n',
     'RcRegistryWriterKind kind,uint64_t pinned_image,RcRegistryBufferPhaseExtent *phase) {\n')
edit(effects, '''    if (result==RC_REGISTRY_OK) {
        EffectClaim *claim=claims;
        for (uint32_t i=0;kind==RC_REGISTRY_BUFFER && i<effect_count;i++,claim=claim->next)
''', '''    if (result==RC_REGISTRY_OK && phase) {
        for (uint32_t i=0;i<effect_count;i++) phase[i]=(RcRegistryBufferPhaseExtent){tickets[i],effects[i]};
        RcRegistryPosition read={e->position.scene,e->position.ordinal-1};
        result=rc_registry_buffer_phase_bind(rc_registry_runtime(),phase,effect_count,read);
        if (result!=RC_REGISTRY_OK) {
            rc_registry_write_cancel_extents(rc_registry_runtime(),tickets,effect_count);
            memset(phase,0,(size_t)effect_count*sizeof *phase);
        }
    }
    if (result==RC_REGISTRY_OK) {
        EffectClaim *claim=claims;
        for (uint32_t i=0;kind==RC_REGISTRY_BUFFER && i<effect_count;i++,claim=claim->next)
''')
needle = '    return add_intervals(e,effects,effect_count,descriptors,descriptor_count,kind,0);\n}\n'
edit(effects, needle, '''    return add_intervals(e,effects,effect_count,descriptors,descriptor_count,kind,0,NULL);
}

RcRegistryResult resource_effects_add_buffer_phase(ResourceCommandEffects *e,const RcInterval *intervals,
                                                   uint32_t count,RcRegistryBufferPhaseExtent *phase) {
    if (!phase || !count || !e || !(e->position.ordinal&1)) return RC_REGISTRY_INVALID;
    memset(phase,0,(size_t)count*sizeof *phase);
    return add_intervals(e,intervals,count,intervals,count,RC_REGISTRY_BUFFER,0,phase);
}
''')
edit(effects, 'return add_intervals(e,intervals,count,intervals,count,RC_REGISTRY_IMAGE,image);',
     'return add_intervals(e,intervals,count,intervals,count,RC_REGISTRY_IMAGE,image,NULL);')

api = paths[2]
edit(api, 'RcRegistryResult resource_effects_add_intervals(ResourceCommandEffects *,',
     '''// The exact native buffer descriptors enter the ordinary effect ledger and expose its own writer tickets.
RcRegistryResult resource_effects_add_buffer_phase(ResourceCommandEffects *, const RcInterval *, uint32_t,
                                                  RcRegistryBufferPhaseExtent *);
RcRegistryResult resource_effects_add_intervals(ResourceCommandEffects *,''')

for path in paths:
    target = work / 'phase-edit' / path
    target.parent.mkdir(exist_ok=True, parents=True)
    target.write_text(files[path], encoding='utf-8', newline='\n')
(work / 'phase-ledger.patch').write_text(''.join(
    ''.join(difflib.unified_diff(original[p].splitlines(keepends=True),files[p].splitlines(keepends=True),'a/'+p,'b/'+p))
    for p in paths),encoding='utf-8',newline='\n')
