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

