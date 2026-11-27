from pathlib import Path
from difflib import unified_diff
stage=Path('build/private-gpa-definite')
patch=[]
def edit(name, changes):
    source=Path(name).read_bytes()
    after=source.decode().replace('\r\n','\n')
    for old,new in changes:
        assert after.count(old)==1,(name,old,after.count(old))
        after=after.replace(old,new,1)
    data=(after.replace('\n','\r\n') if b'\r\n' in source else after).encode()
    patch.extend(unified_diff(source.decode().splitlines(True),data.decode().splitlines(True),'a/'+name,'b/'+name))

edit('tests/resource_writer_check.py',[
('''    draws(); scopes(); shared_manifests(); shaders(); images(); rc_registry_destroy(test_registry);''',
'''    draws(); scopes(); shared_manifests(); shaders(); images();
    assert(!definite_scopes); // This extracted writer suite has no native projected donor inputs.
    rc_registry_destroy(test_registry);'''),
])
edit('tests/ordered_dispatch_preparation_check.py',[
('''    E_DISPATCH, E_INDIRECT, E_WRITES, E_INDIRECT_COUNT, E_INDIRECT_BOUND,''',
'''    E_DISPATCH, E_INDIRECT, E_GPA_PROOF, E_WRITES, E_INDIRECT_COUNT, E_INDIRECT_BOUND,'''),
('''static void storage_images_written(VkExec *ex) {
    assert(ex == active && nevents && (events[nevents - 1] == E_DISPATCH || events[nevents - 1] == E_INDIRECT));''',
'''// The real GPA table/settlement implementation is covered by gpa_check. Verify the direct emitter passes the
// exact selected arguments only after the actual dispatch. Indirect emission cannot request this proof.
static void dispatch_gpa_definite_written(const p_dispatch *payload, const GfxShader *shader,
                                            VkPipeline pipeline, const VkPipeInfo *info) {
    assert(payload->x == 2 && payload->y == 3 && payload->z == 5 && shader == &old_shader &&
           pipeline == compute_pipeline && info == &compute_info && nevents && events[nevents - 1] == E_DISPATCH);
    record(E_GPA_PROOF);
}
static void storage_images_written(VkExec *ex) {
    assert(ex == active && nevents && (events[nevents - 1] == E_GPA_PROOF || events[nevents - 1] == E_INDIRECT));'''),
('''{E_BARRIER,E_PIPE_BIND,E_RESOURCES,E_DISPATCH,E_WRITES};''',
'''{E_BARRIER,E_PIPE_BIND,E_RESOURCES,E_DISPATCH,E_GPA_PROOF,E_WRITES};'''),
])
(stage/'gpa-fixture-seams.patch').write_bytes(''.join(patch).encode())
