from pathlib import Path
p=Path('build/private-buffer-source/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('''static int graphics_vertices_record(VkExec *ex, VkExecGraphicsDraw *draw) {
    GraphicsVertices *vertices = &draw->vertices;''','''static int graphics_vertices_record(VkExec *ex, VkExecGraphicsDraw *draw) {
    if (rc_registry_position_compare(draw->read_position, vk_exec_resource_position())) {
        vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained graphics input reached a different operation");
        return 0;
    }
    GraphicsVertices *vertices = &draw->vertices;''')
a='''    if (!graphics_vertices_record(ex, draw)) return 0;
    draw->activated = 1;'''
one(a,'''    if (!graphics_vertices_record(ex, draw)) return 0;
    if (draw->direct_index) {
        if (!vk_mem_span_record_input(draw->index_hold, &draw->index)) {
            vk_exec_required_graphics_unavailable(ex, draw->opcode, "retained index mapping changed");
            return 0;
        }
        graphics_record_input_provider(ex, &draw->index_hold);
    }
    draw->activated = 1;''')
a='''    if (direct_index) {
        VkExecGraphicsDraw *draw = graphics_current;
        sp = draw->index;
        if (!vk_mem_span_record_input(draw->index_hold, &sp)) {
            vk_exec_required_graphics_unavailable(ex, OP_DRAW_IDX, "retained index mapping changed");
            return;
        }
        graphics_record_input_provider(ex, &draw->index_hold);
    } else if (!pinned_indices && graphics_current && !graphics_current->compatibility) {'''
one(a,'''    if (direct_index) sp = graphics_current->index;
    else if (!pinned_indices && graphics_current && !graphics_current->compatibility) {''')
p.write_text(s)
p=Path('build/private-buffer-source/tests/indirect_span_capture_check.py')
s=p.read_text().replace('    VkPipeState state;\n    struct {const VkPipeInfo *info;} use;',
                         '    VkPipeState state;\n    RcRegistryPosition read_position;\n    struct {const VkPipeInfo *info;} use;')
s=s.replace('VkExecGraphicsDraw draw={.opcode=1,.state=ex.pipe,.use={&info}};',
            'position=(RcRegistryPosition){11,4};\n    VkExecGraphicsDraw draw={.opcode=1,.state=ex.pipe,.read_position=position,.use={&info}};')
a='    assert(physical->refs==2&&window->refs==2);\n    // A remap'
b='''    assert(physical->refs==2&&window->refs==2);
    position.ordinal+=2;
    assert(!graphics_vertices_record(&ex,&draw)&&fail==1&&!batch.ninput_providers);
    position=draw.read_position;
    // A remap'''
assert s.count(a)==1
s=s.replace(a,b).replace('&&!graphics_vertices_record(&ex,&draw)&&fail==1);','&&!graphics_vertices_record(&ex,&draw)&&fail==2);')
p.write_text(s)
