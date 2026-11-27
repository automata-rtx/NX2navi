from pathlib import Path
from difflib import unified_diff

name='tests/storage_phase_consumers_check.py'
stage=Path('build/private-mfb-descriptors')
source=Path(name).read_bytes()
before=source.decode().replace('\r\n','\n')
after=before
def edit(old,new,count=1):
    global after
    assert after.count(old)==count,(old,after.count(old),count)
    after=after.replace(old,new)

edit('''    assert dependencies.index("mfb_scratch_cohort_ready(") < dependencies.index("mfb_storage_phase_ready(")''',
'''    assert dependencies.index("mfb_scratch_cohort_ready(") < dependencies.index("mfb_storage_phase_ready(")
    assert dependencies.index("mfb_storage_phase_ready(") < dependencies.index("graphics_phase_descriptors_ready(")
    assert all(part in dependencies for part in ("&mfb->task.descriptors", "&mfb->mesh.descriptors",
                                                 "graphics_descriptors_ready(ex, draw, 1)"))
    late_final = extract(source, "mfb_final_late")
    assert late_final.index("graphics_pipeline_ready(") < late_final.index("graphics_descriptors_ready(")
    final = extract(source, "mfb_draw")
    assert final.index("draw_descriptor_grant_current(ex, draw->use.info") < final.index("graphics_record_state(")''')
edit('''    VkExecGraphicsScratch *scratch;
} MfbPhaseUse;''','''    VkExecGraphicsScratch *scratch;
    DrawDescriptorGrant descriptors;
} MfbPhaseUse;''')
edit('''static const VkPipeInfo *selected_info;
''','''static const VkPipeInfo *selected_info;
static DrawDescriptorGrant *descriptor_binding_grant;
static struct DrawDescriptorCell *consumed[4];
static uint32_t nconsumed;
static int draw_descriptor_grant_current(const VkExec *ex, const VkPipeInfo *info, const DrawDescriptorGrant *grant,
                                         uint64_t ordinal) {
    assert(ex->fence == 5);
    return grant->info == info && grant->ordinal == ordinal && grant->set[0];
}
''')
edit('''    assert(ex->dc->mfb_stage && scoped && selected_info == info && !selected_draw);
    note(BIND);''','''    assert(ex->dc->mfb_stage && scoped && selected_info == info && !selected_draw);
    assert(descriptor_binding_grant && descriptor_binding_grant->info == info &&
           descriptor_binding_grant->ordinal == ex->resource_op && descriptor_binding_grant->set[0]);
    note(BIND);
    if (failed_binding) return;
    for (uint32_t i = 0; i < nconsumed; i++) assert(consumed[i] != descriptor_binding_grant->set[0]);
    assert(nconsumed < sizeof consumed / sizeof *consumed);
    consumed[nconsumed++] = descriptor_binding_grant->set[0];
    descriptor_binding_grant->set[0] = NULL;''')
edit('''.dc = &dc, .cb = (VkCommandBuffer)(uintptr_t)1, .fence = 5''',
'''.dc = &dc, .cb = (VkCommandBuffer)(uintptr_t)1, .fence = 5, .resource_op = 12''')
edit('''    MfbPhaseUse phase = {.info = &phase_info, .pipeline = (VkPipeline)(uintptr_t)4,
        .shader = (const GfxShader *)(uintptr_t)3, .scratch = (VkExecGraphicsScratch *)(uintptr_t)2};''',
'''    MfbPhaseUse task = {.info = &phase_info, .pipeline = (VkPipeline)(uintptr_t)4,
        .shader = (const GfxShader *)(uintptr_t)3, .scratch = (VkExecGraphicsScratch *)(uintptr_t)2,
        .descriptors = {.info = &phase_info, .ordinal = ex.resource_op, .set = {(struct DrawDescriptorCell *)(uintptr_t)5}}};
    MfbPhaseUse mesh = task;
    mesh.descriptors.set[0] = (struct DrawDescriptorCell *)(uintptr_t)6;''')
edit('''&phase, grant, &owner, 0, NVN_STAGE_TASK''','''&task, grant, &owner, 0, NVN_STAGE_TASK''')
edit('''&phase, grant, &owner, 1, NVN_STAGE_MESH''','''&mesh, grant, &owner, 1, NVN_STAGE_MESH''',4)
edit('''    assert(owner.issued == 1 && selected_draw == &draw && !dc.mfb_stage && ex.recorded == 1);

    nevents = 0;''','''    assert(owner.issued == 1 && selected_draw == &draw && !dc.mfb_stage && ex.recorded == 1 &&
           !descriptor_binding_grant && !task.descriptors.set[0] && mesh.descriptors.set[0] && nconsumed == 1);

    // The next actual native part has a different command buffer but the same frame and logical operation.
    ex.cb = (VkCommandBuffer)(uintptr_t)2;
    nevents = 0;
    mesh.descriptors.ordinal++;
    assert(!mfb_dispatch(&ex, OP_DRAW_MESH, &mesh, grant, &owner, 1, NVN_STAGE_MESH, indirect, 16, 1));
    assert(!nevents && nconsumed == 1 && owner.issued == 1);
    mesh.descriptors.ordinal--;
''')
edit('''    assert(nevents == 5 && events[3] == BEGIN && events[4] == END && owner.issued == 1);
    rejected_begin = 0;
    assert(mfb_dispatch''','''    assert(nevents == 5 && events[3] == BEGIN && events[4] == END && owner.issued == 1 && nconsumed == 2);
    assert(!mesh.descriptors.set[0] && !descriptor_binding_grant);
    // A distinct trial prepares a new set. A bind recorded before a failed native phase is not reusable.
    mesh.descriptors.set[0] = (struct DrawDescriptorCell *)(uintptr_t)7;
    rejected_begin = 0;
    assert(mfb_dispatch''')
edit('''    assert(owner.issued == 3);

    MfbDraw late''','''    assert(owner.issued == 3 && nconsumed == 3 && !descriptor_binding_grant);

    MfbDraw late''')
data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
(stage/'edit'/name).write_bytes(data)
(stage/'mfb-descriptor-fixture.patch').write_bytes(''.join(unified_diff(source.decode().splitlines(True),
    data.decode().splitlines(True),'a/'+name,'b/'+name)).encode())
