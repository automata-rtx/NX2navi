from pathlib import Path
p=Path('build/private-pending-mirror/tests/indirect_span_capture_check.py')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('mirror_end = source.index("\\n}", mirror) + 2',
    '''mirror_end = source.index("\\n}", mirror) + 2
pending_scene = source.index("static uint64_t mirror_pending_scene(const PoolRec *pool) {")
pending_scene_end = source.index("\\n}", pending_scene) + 2''')
one('    uint32_t acc_sub,vd_use_sub;','    uint32_t acc_sub,vd_use_sub,mirror_checked_sub;')
one('''    assert(!direct&&imported.refs==1&&!imported.mirror_input_refs);
    imported.mstate=MS_ON;''',
    '''    assert(!direct&&imported.refs==1&&!imported.mirror_input_refs);
    imported.mirror_checked_sub=msub;
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_OK);
    assert(exact.buffer==imported.buf&&exact.avail==size&&imported.refs==2&&!imported.mirror_input_refs);
    assert(vk_mem_span_record_input(direct,&exact)&&!mirror_syncs);
    msub++;
    imported.mirror_checked_sub=msub; // Even the same result in a new scene is a new cutoff.
    assert(!vk_mem_span_capture_current(direct,&exact)&&!vk_mem_span_record_input(direct,&exact));
    assert(!vk_mem_span_take_input_provider(&direct).pool);
    vk_mem_span_capture_release(&direct);
    assert(vk_mem_span_native_input(args,size,1,&exact,&direct)==RC_REGISTRY_OK);
    imported.mstate=MS_ON;
    assert(!vk_mem_span_record_input(direct,&exact)&&!mirror_syncs); // Installed mirror supersedes the import.
    vk_mem_span_capture_release(&direct);''')
one('source[vectors:vectors_end] + "\\n" + source[expected:expected_end] + "\\n" + source[mirror:mirror_end] + "\\n" +',
    '''source[vectors:vectors_end] + "\\n" + source[expected:expected_end] + "\\n" +
                 source[pending_scene:pending_scene_end] + "\\n" + source[mirror:mirror_end] + "\\n" +''')
p.write_text(s)
