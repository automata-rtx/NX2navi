from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-compute-descriptors')
patch=[]
def edit(name, changes):
    source=Path(name).read_bytes()
    before=source.decode().replace('\r\n','\n')
    after=before
    for old,new in changes:
        assert after.count(old)==1,(name,old,after.count(old))
        after=after.replace(old,new,1)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
    (stage/'edit'/name).write_bytes(data)
    patch.extend(unified_diff(source.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))

edit('tests/ordered_dispatch_preparation_check.py',[
('''    assert(ex == active && info == &compute_info && twin_dispatch);
    assert(!info->pool''','''    assert(ex == active && info == &compute_info && twin_dispatch);
    verify_descriptor_binding(ex, info);
    assert(!info->pool'''),
('''static void bind_resources(VkExec *ex, const VkPipeInfo *info) {''','''static void verify_descriptor_binding(VkExec *ex, const VkPipeInfo *info);
static void bind_resources(VkExec *ex, const VkPipeInfo *info) {'''),
('''static VkExecDispatch *dispatch_current=&caller;''','''static VkExecDispatch *dispatch_current=&caller;
static DrawDescriptorGrant *descriptor_binding_grant;
static int descriptor_refused;
static uint32_t descriptor_prepared, descriptor_consumed;
static void verify_descriptor_binding(VkExec *ex, const VkPipeInfo *info) {
    if (!descriptor_binding_grant) return;
    assert(descriptor_binding_grant == &dispatch_current->descriptors && descriptor_binding_grant->info == info &&
           descriptor_binding_grant->ordinal == ex->resource_op && descriptor_prepared && !descriptor_consumed);
    if (!deferred_binding) descriptor_consumed++;
}'''),
('''static void before_ready(void) { no_effects(); assert(!touches); }''','''static void before_ready(void) { no_effects(); assert(!touches); }

static void draw_descriptor_grant_release(DrawDescriptorGrant *grant) {
    *grant = (DrawDescriptorGrant){0};
}
static int draw_descriptor_grant_current(const VkExec *ex, const VkPipeInfo *info, const DrawDescriptorGrant *grant,
                                         uint64_t ordinal) {
    assert(ex == &exec && ordinal == ORDINAL);
    return grant->info == info && grant->ordinal == ordinal;
}
static VkExecGraphicsResult draw_descriptor_grant_prepare(VkExec *ex, const VkPipeInfo *info,
                                                           DrawDescriptorGrant *grant, int ordered) {
    before_ready();
    assert(ex == &exec && info == &compute_info && ordered && ex->fence == SCENE && ex->resource_op == ORDINAL);
    descriptor_prepared++;
    assert(!grant->info && !descriptor_consumed);
    if (descriptor_refused) {
        grant->refusal = VK_ERROR_OUT_OF_DEVICE_MEMORY;
        grant->refused_set = 0;
        return VK_EXEC_GRAPHICS_UNAVAILABLE;
    }
    grant->info = info;
    grant->ordinal = ex->resource_op;
    return VK_EXEC_GRAPHICS_READY;
}'''),
('''    replace_scope_while_waiting=0;
    recording_scene=SCENE;''','''    replace_scope_while_waiting=0;
    descriptor_refused=descriptor_prepared=descriptor_consumed=0;
    recording_scene=SCENE;'''),
('''        assert(ins==1&&outs==1&&declarations==1&&emits==1&&releases==1);''','''        assert(ins==1&&outs==1&&declarations==1&&emits==1&&releases==1);
        assert(descriptor_prepared == 1 && descriptor_consumed == 1 && !descriptor_binding_grant);'''),
('''static void check_incompatible_registration(void) {''','''static void check_descriptor_refusal(void) {
    reset(&direct.op);
    descriptor_refused = 1;
    assert(!run_selected(&exec, &direct.op, NULL));
    assert(failed && descriptor_prepared == 1 && !descriptor_consumed && !descriptor_binding_grant);
    assert(!outs && !declarations && !emits && !releases && !selection.owned);
}
static void check_incompatible_registration(void) {'''),
('''    vk_exec_dispatch_validate(&exec,&dispatch,OP_DISPATCH_IND,&indirect.payload);
    VkExecDispatch *prior=vk_exec_dispatch_enter(&dispatch);''','''    vk_exec_dispatch_validate(&exec,&dispatch,OP_DISPATCH_IND,&indirect.payload);
    exec.resource_op = ORDINAL; // The fixture emulates the walker's actual operation assignment.
    VkExecDispatch *prior=vk_exec_dispatch_enter(&dispatch);'''),
('''    vk_exec_dispatch_validate(&exec,&retry,OP_DISPATCH_IND,&indirect.payload);
    VkExecDispatch *prior=vk_exec_dispatch_enter(&retry);''','''    vk_exec_dispatch_validate(&exec,&retry,OP_DISPATCH_IND,&indirect.payload);
    exec.resource_op = ORDINAL;
    VkExecDispatch *prior=vk_exec_dispatch_enter(&retry);'''),
('''    check_incompatible_registration();''','''    check_incompatible_registration();
    check_descriptor_refusal();'''),
])
edit('tests/descriptor_grant_check.py',[
('''    assert(draw_descriptor_grant_current(&ex, &select, &draw.descriptors));
    assert(!draw_descriptor_grant_current(&ex, &different, &draw.descriptors));''','''    assert(draw_descriptor_grant_current(&ex, &select, &draw.descriptors, ex.resource_op));
    assert(!draw_descriptor_grant_current(&ex, &different, &draw.descriptors, ex.resource_op));'''),
('''    draw_descriptor_grant_release(&draw.descriptors);
    vk_exec_draw_descriptor_shutdown();''','''    draw_descriptor_grant_release(&draw.descriptors);

    const VkPipeInfo compute = {.n_sets = 1, .set_layout = select.set_layout};
    DrawDescriptorGrant compute_grant = {0};
    fail_create = 0;
    uint32_t pre = allocations;
    assert(draw_descriptor_grant_prepare(&ex, &compute, &compute_grant, 1) == VK_EXEC_GRAPHICS_READY);
    DrawDescriptorCell *pending = compute_grant.set[0];
    assert(pending && allocations == pre + 1);
    assert(!draw_descriptor_grant_current(&ex, &compute, &compute_grant, ex.resource_op + 1));
    assert(draw_descriptor_grant_prepare(&ex, &compute, &compute_grant, 1) == VK_EXEC_GRAPHICS_READY);
    assert(compute_grant.set[0] == pending && allocations == pre + 1);
    descriptor_binding_grant = &compute_grant;
    has_effect = 1;
    assert(draw_descriptor_bind_set(&ex, &compute, 0) == pending->set);
    assert(!draw_descriptor_bind_set(&ex, &compute, 0) && allocations == pre + 1);
    descriptor_binding_grant = NULL;
    draw_descriptor_grant_release(&compute_grant);
    has_effect = 0;
    assert(!c.unused_descriptors);
    draw_descriptor_pools_complete(&c);
    vk_exec_draw_descriptor_shutdown();'''),
('''    prepare = between(text, 'static int draw_descriptor_service(', 'static VkExecGraphicsResult graphics_draw_select(')''','''    header = SOURCE.with_name('vk_exec.h').read_text(encoding='utf-8')
    grant_type = between(header, 'typedef struct {\\n    struct CbRes *owner;', 'typedef struct VkExecDispatch {')
    prepare = between(text, 'static int draw_descriptor_service(', 'static int graphics_load_pool_members_disjoint(')'''),
("""    assert 'draw_descriptor_grant_current(ex, draw->use.info, &draw->descriptors)' in text""",
"""    assert 'draw_descriptor_grant_current(ex, draw->use.info, &draw->descriptors, ex->resource_op)' in text
    assert 'draw_descriptor_grant_prepare(ex, dispatch->info, &dispatch->descriptors, 1)' in text"""),
('''(PREFIX, declarations, CB, allocator, prepare, TEST)''','''(PREFIX, grant_type, declarations, CB, allocator, prepare, TEST)'''),
])
(stage/'compute-descriptor-fixtures.patch').write_bytes(''.join(patch).encode())





