from pathlib import Path
d=Path('build/private-buffer-source/tests')
p=d/'ordered_graphics_feedback_check.py'
s=p.read_text()
a='''    VkMemSpan indirect;
    VkMemSpanCapture *indirect_hold;'''
b='''    VkMemSpan indirect;
    VkMemSpanCapture *indirect_hold;
#if REAL_VERTEX_INPUT
    int direct_index;
    VkMemSpan index;
    VkMemSpanCapture *index_hold;
#endif'''
assert s.count(a)==1
s=s.replace(a,b)
a='''static int graphics_argument_use(VkExec *ex, uint32_t opcode, uint64_t addr, uint64_t bytes,'''
b='''#if REAL_VERTEX_INPUT
static int graphics_vertices_record(VkExec *ex,VkExecGraphicsDraw *draw) { assert(ex&&draw);return 1; }
static int vk_mem_span_record_input(const VkMemSpanCapture *hold,const VkMemSpan *span) {
    (void)hold;(void)span;assert(0);return 0;
}
static void graphics_record_input_provider(VkExec *ex,VkMemSpanCapture **hold) { (void)ex;(void)hold;assert(0); }
#endif
static int graphics_argument_use(VkExec *ex, uint32_t opcode, uint64_t addr, uint64_t bytes,'''
assert s.count(a)==1
s=s.replace(a,b)
a='''        STUBS, function(draw, "feedback_overlap"),'''
b='''        f"#define REAL_VERTEX_INPUT {int('static int graphics_vertices_record(' in draw)}",
        STUBS, function(draw, "feedback_overlap"),'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
p=d/'ordered_sample_restore_check.py'
s=p.read_text()
a='''    VkMemSpanCapture *index_hold, *indirect_hold;
    VkPipeState state;'''
b='''    VkMemSpanCapture *index_hold, *indirect_hold;
#if REAL_VERTEX_INPUT
    int direct_index, vertices;
#endif
    VkPipeState state;'''
assert s.count(a)==1
s=s.replace(a,b)
a='''static int vk_exec_graphics_pass_current(const VkExec *ex, const VkExecGraphicsPass *pass) {'''
b='''#if REAL_VERTEX_INPUT
static void vk_mem_span_capture_release(VkMemSpanCapture **hold) { assert(*hold);*hold=NULL; }
static int graphics_vertices_current(const VkExec *ex,const VkExecGraphicsDraw *draw) { assert(ex&&draw);return 1; }
static void vk_exec_graphics_vertices_release(int *vertices) { assert(vertices&&!*vertices); }
#endif
static int vk_exec_graphics_pass_current(const VkExec *ex, const VkExecGraphicsPass *pass) {'''
assert s.count(a)==1
s=s.replace(a,b)
a='''source = f"#define REAL_REPLAN {int(real_replan)}\\n#define REAL_DRAW_POOL {int(real_draw_pool)}\\n"'''
b='''real_vertex_input = "static int graphics_vertices_record(" in DRAW
source = (f"#define REAL_REPLAN {int(real_replan)}\\n#define REAL_DRAW_POOL {int(real_draw_pool)}\\n"
          f"#define REAL_VERTEX_INPUT {int(real_vertex_input)}\\n")'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
