import hashlib
from pathlib import Path

CHANGES = ("runtime/vk_exec.c", "runtime/vk_texture.c")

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
    src = edit_function(original, 'int vk_exec_request_gpa_prefix(', 'static int gpa_source_current(', [
        ('''    if (!prepare || prepare->ex != ex || x_cur != ex || vk_exec_shared() || Q.drained != Q.out ||
        vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed() ||
        rc_registry_position_compare(read, vk_exec_resource_position()) || ex->resource_op != ex->resource_next ||
        !rc_registry_position_compare(read, prepare->attempted) ||
        ex->tonemap_extent.width || ex->hud_alpha_attachment || !vk_exec_effects_unrecorded(prepare->effect)) return 0;''',
         '''    const char *veto = NULL;
    if (!prepare) veto = "no serial operation";
    else if (prepare->ex != ex || x_cur != ex) veto = "different recorder";
    else if (vk_exec_shared()) veto = "worker group";
    else if (Q.drained != Q.out) veto = "earlier worker groups";
    else if (vk_sync_stopping() || vk_device_is_lost() || vk_exec_recording_failed()) veto = "stopped";
    else if (rc_registry_position_compare(read, vk_exec_resource_position())) veto = "different read position";
    else if (ex->resource_op != ex->resource_next) veto = "following operations declared";
    else if (!rc_registry_position_compare(read, prepare->attempted)) veto = "already retried";
    else if (ex->tonemap_extent.width) veto = "reconstructed render target";
    else if (ex->hud_alpha_attachment) veto = "HUD alpha target";
    else if (!vk_exec_effects_unrecorded(prepare->effect)) veto = "current effect recorded";
    if (veto) {
        rt_log("probe GPA recorder: %s at %llu/%llu, current op %llu next %llu current recorder %d prepare %d "
               "group chunk %d guest opcode %u step opcode %u ops %u scratch %d",
               veto, (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               (unsigned long long)ex->resource_op, (unsigned long long)ex->resource_next, x_cur == ex, prepare != NULL,
               rw_chunk != NULL, gpa_probe.opcode, gpa_probe.typed, gpa_probe.ops, gpa_probe.scratch);
        return 0;
    }'''),
        ('''        if (target->image && target->img && target->image != target->img->image) return 0;''',
         '''        if (target->image && target->img && target->image != target->img->image) {
            rt_log("probe GPA recorder: alternate render target at %llu/%llu attachment %u format %u",
                   (unsigned long long)read.scene, (unsigned long long)read.ordinal, i, (unsigned)target->format);
            return 0;
        }'''),
        ('''    if (!vk_gpa_write_prefix_ready(&request)) return 0;''',
         '''    if (!vk_gpa_write_prefix_ready(&request)) {
        rt_log("probe GPA recorder: producer unavailable at %llu/%llu for %llu/%llu writer %llu/%u",
               (unsigned long long)producer.scene, (unsigned long long)producer.ordinal,
               (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               (unsigned long long)guard.id, guard.index);
        return 0;
    }
    rt_log("probe GPA recorder: accepted %llu/%llu for %llu/%llu",
           (unsigned long long)producer.scene, (unsigned long long)producer.ordinal,
           (unsigned long long)read.scene, (unsigned long long)read.ordinal);''')
    ])

    src = edit_function(src, 'static _Thread_local GpaReadPreparation *gpa_read_preparation;', 'int vk_exec_request_gpa_prefix(', [
        ('static _Thread_local GpaReadPreparation *gpa_read_preparation;',
         '''static _Thread_local GpaReadPreparation *gpa_read_preparation;
typedef struct { uint32_t opcode, typed, ops; int scratch; } GpaProbeOperation;
static _Thread_local GpaProbeOperation gpa_probe;'''),
    ])
    return edit_function(src, '            GpaReadPreparation gpa_prepare =', '            if (gpa_prepare.request.guard.id &&', [
        ('            gpa_read_preparation = may_park ? &gpa_prepare : NULL;',
         '''            GpaProbeOperation previous_probe = gpa_probe;
            gpa_probe = (GpaProbeOperation){h->op, step ? step->opcode : 0, step ? step->ops : 0, !!scratch_grant};
            gpa_read_preparation = may_park ? &gpa_prepare : NULL;'''),
        ('            gpa_read_preparation = previous_gpa;',
         '''            gpa_read_preparation = previous_gpa;
            gpa_probe = previous_probe;'''),
    ])

def add_astc_trace(original):
    assert hashlib.sha256(original).hexdigest() == "65a2c0292b6d3981b90dede90fc588d2e62f6c92c82dbb00d9a15ebabebe2326"
    source = Path(__file__).resolve().parent.parent / "combined-next7-gpa-prefix/field-source-diagnostic-input/vk_texture.c"
    changed = source.read_bytes()
    assert hashlib.sha256(changed).hexdigest() == "f8a79525298183e7d774b3ac8fb4a6a6e160fb00cff9822c0ba91542f6940fd4"
    seam = b"        source_note_refusal(e, SOURCE_REFUSAL_SNAPSHOT_MISSING,"
    i, j = original.index(seam), changed.index(seam)
    offset = j - i
    assert offset > 0 and original[:i] == changed[:i] and original[i:] == changed[j:]
    return changed

def texture(original):
    return edit_function(original, 'int vk_texture_sample_wait_gpa_locked(', 'void vk_texture_lock(', [
        ('''    if (tex_deferred) return 0;''',
         '''    if (tex_deferred) {
        rt_log("probe GPA selection: preexisting defer for slot %d", logical);
        return 0;
    }'''),
        ('''    if (texture_registration_resolve(logical, &history, &native) != VK_TEXTURE_REGISTRATION_CURRENT) return 0;''',
         '''    int registration_state = texture_registration_resolve(logical, &history, &native);
    if (registration_state != VK_TEXTURE_REGISTRATION_CURRENT) {
        rt_log("probe GPA selection: registration state %d for slot %d native %d", registration_state, logical, native);
        return 0;
    }'''),
        ('''    if (!e || !tslots[native].registration || e->source_refusal != SOURCE_REFUSAL_AUTHORITY ||
        e->source_refusal_result != RC_REGISTRY_BLOCKED || !source_private_sample(e) ||
        !source_mapping_domain_current(e) || !mem_backing_current(e->source_mapping->lease)) return 0;''',
         '''    const char *veto = NULL;
    if (!e) veto = "source association absent";
    else if (!tslots[native].registration) veto = "native registration absent";
    else if (e->source_refusal != SOURCE_REFUSAL_AUTHORITY || e->source_refusal_result != RC_REGISTRY_BLOCKED)
        veto = "different source refusal";
    else if (!source_private_sample(e)) veto = "mutable source";
    else if (!source_mapping_domain_current(e)) veto = "changed source domain";
    else if (!mem_backing_current(e->source_mapping->lease)) veto = "changed source mapping";
    if (veto) {
        rt_log("probe GPA selection: %s for slot %d native %d stage %u result %u mirrored %d GPU owned %d "
               "gone %d dirty %d bound %d split fill %d material writable %d",
               veto, logical, native, e ? e->source_refusal : 0, e ? e->source_refusal_result : 0,
               e && e->pub.mirrored, e && e->pub.gpu_owned, e && e->pub.gone, e && e->gpu_dirty,
               e && e->bound_to, e && e->sfill, e && e->material_writable);
        return 0;
    }'''),
        ('''    if (!rc_registry_position_valid(read) || rc_registry_position_compare(read, e->source_refusal_position)) return 0;''',
         '''    if (!rc_registry_position_valid(read) || rc_registry_position_compare(read, e->source_refusal_position)) {
        rt_log("probe GPA selection: different observed position for slot %d at %llu/%llu vs %llu/%llu", logical,
               (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               (unsigned long long)e->source_refusal_position.scene, (unsigned long long)e->source_refusal_position.ordinal);
        return 0;
    }'''),
        ('''        if (blocker.guard_reason != RC_REGISTRY_GUARD_GPA_PROJECTION ||
            blocker.reason != RC_REGISTRY_DIAG_SOURCE_PENDING_BUFFER ||
            !vk_exec_request_gpa_prefix(ex, blocker.sample.writer, blocker.sample.position, read, *interval)) return 0;''',
         '''        if (blocker.guard_reason != RC_REGISTRY_GUARD_GPA_PROJECTION ||
            blocker.reason != RC_REGISTRY_DIAG_SOURCE_PENDING_BUFFER) {
            rt_log("probe GPA selection: distinct blocker reason %u guard reason %u for slot %d", blocker.reason,
                   blocker.guard_reason, logical);
            return 0;
        }
        if (!vk_exec_request_gpa_prefix(ex, blocker.sample.writer, blocker.sample.position, read, *interval)) return 0;'''),
        ('''    }
    return 0;
}''', '''    }
    rt_log("probe GPA selection: no current blocker for slot %d", logical);
    return 0;
}''')
    ])

def patched(name, original):
    if name == CHANGES[0]:
        return recorder(original)
    assert name == CHANGES[1]
    return texture(add_astc_trace(original))
