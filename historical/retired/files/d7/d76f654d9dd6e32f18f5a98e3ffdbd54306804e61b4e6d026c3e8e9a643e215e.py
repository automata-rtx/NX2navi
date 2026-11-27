CHANGES = ("runtime/vk_exec.c", "runtime/vk_gpa.c", "runtime/resource_core_registry.c")

def edit_function(original, start, end, changes):
    newline = b"\r\n" if b"\r\n" in original else b"\n"
    begin = original.index(start.encode())
    finish = original.index(end.encode(), begin)
    text = original[begin:finish].decode().replace("\r\n", "\n")
    for old, new in changes:
        assert text.count(old) == 1, old
        text = text.replace(old, new)
    return original[:begin] + text.encode().replace(b"\n", newline) + original[finish:]

def recorder(original):
    return edit_function(original, 'static int prepare_ordered_gpa_source(', 'static int prepare_ordered_scratch(', [
        ('''    if (rc_registry_reopen_unemitted(rc_registry_runtime(), request->read) != RC_REGISTRY_OK ||
        !vk_gpa_write_prefix_ready(request)) goto refused;''',
         '''    RcRegistryResult reopen = rc_registry_reopen_unemitted(rc_registry_runtime(), request->read);
    int ready = reopen == RC_REGISTRY_OK && vk_gpa_write_prefix_ready(request);
    if (!ready) {
        rt_log("probe GPA recovery: reopen=%u writer-ready=%d selected=%d native-indirect=%d",
               reopen, ready, prepare->dispatch.selected, prepare->dispatch.buffer != 0);
        goto refused;
    }'''),
        ('''    if (result == VK_SYNC_PROGRESS_COMPLETE && vk_gpa_write_prefix_complete(request) &&
        prepare->registration == vk_texture_registration_publication() && gpa_source_current(request->source) &&
        (!prepare->dispatch.buffer || prepare->dispatch.topology == vk_mem_gen())) {''',
         '''    int settled = result == VK_SYNC_PROGRESS_COMPLETE && vk_gpa_write_prefix_complete(request);
    uint64_t registration = settled ? vk_texture_registration_publication() : 0;
    int source = settled && prepare->registration == registration && gpa_source_current(request->source);
    uint64_t topology = source && prepare->dispatch.buffer ? vk_mem_gen() : 0;
    if (source && (!prepare->dispatch.buffer || prepare->dispatch.topology == topology)) {'''),
        ('''        return 1;
    }
refused:''',
         '''        return 1;
    }
    rt_log("probe GPA recovery: signal-result=%d settled=%d registration=%llu/%llu source-current=%d "
           "argument-topology=%llu/%llu selected=%d native-indirect=%d",
           result, settled, (unsigned long long)prepare->registration, (unsigned long long)registration,
           source, (unsigned long long)prepare->dispatch.topology, (unsigned long long)topology,
           prepare->dispatch.selected, prepare->dispatch.buffer != 0);
refused:''')
    ])

def projection(original):
    return edit_function(original, 'int vk_gpa_write_prefix_complete(', 'void vk_gpa_write_cancel(', [
        ('''    if (!request || !request->guard.id || request->read.ordinal < 2 ||
        !rc_registry_position_handed(rc_registry_runtime(), (RcRegistryPosition){request->read.scene, request->read.ordinal - 1})) return 0;''',
         '''    if (!request || !request->guard.id || request->read.ordinal < 2 ||
        !rc_registry_position_handed(rc_registry_runtime(), (RcRegistryPosition){request->read.scene, request->read.ordinal - 1})) {
        rt_log("probe GPA recovery: earlier read position not handed");
        return 0;
    }'''),
        ('''        next = scope->next;
        if (!prefix_eligible(scope, request->read)) continue;''',
         '''        next = scope->next;
        if (scope->guard.id == request->guard.id && scope->guard.index == request->guard.index)
            rt_log("probe GPA recovery: actual handoff guard projected=%u uncertain=%u unknown=%d whole=%d eligible=%d",
                   scope->canonical.written.count, scope->canonical.uncertain.count, !!scope->canonical.unknown,
                   !!scope->whole_domain, prefix_eligible(scope, request->read));
        if (!prefix_eligible(scope, request->read)) continue;''')
    ])

def registry(original):
    src = edit_function(original, 'RcRegistryResult rc_registry_reopen_unemitted(', 'RcRegistryResult rc_registry_handoff_through(', [
        ('''        unlock_registry(r);
        return RC_REGISTRY_STALE;''',
         '''        fprintf(stderr, "probe GPA recovery: reopen stale at input %llu/%llu declared %llu/%llu handed %llu/%llu fail-closed %u\\n",
                (unsigned long long)read.scene, (unsigned long long)read.ordinal,
                (unsigned long long)r->declared.scene, (unsigned long long)r->declared.ordinal,
                (unsigned long long)r->handed.scene, (unsigned long long)r->handed.ordinal, r->stats.fail_closed);
        unlock_registry(r);
        return RC_REGISTRY_STALE;'''),
        ('''            !rc_registry_position_compare(w->diagnostic_position, output)) {
            unlock_registry(r);''',
         '''            !rc_registry_position_compare(w->diagnostic_position, output)) {
            fprintf(stderr, "probe GPA recovery: reopen writer %u state=%u kind=%u id=%llu position %llu/%llu diagnostic %llu/%llu\\n",
                    i, (unsigned)w->state, (unsigned)w->kind, (unsigned long long)w->id,
                    (unsigned long long)w->position.scene, (unsigned long long)w->position.ordinal,
                    (unsigned long long)w->diagnostic_position.scene, (unsigned long long)w->diagnostic_position.ordinal);
            unlock_registry(r);'''),
        ('''            (w->image_positions[j].unresolved || w->image_positions[j].active)) {
            unlock_registry(r);''',
         '''            (w->image_positions[j].unresolved || w->image_positions[j].active)) {
            fprintf(stderr, "probe GPA recovery: reopen shared image writer %u active=%u unresolved=%u\\n",
                    i, w->image_positions[j].active, w->image_positions[j].unresolved);
            unlock_registry(r);''')
    ])
    return b'#include <stdio.h>\n' + src

def patched(name, original):
    return dict(zip(CHANGES, (recorder, projection, registry)))[name](original)


