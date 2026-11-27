from pathlib import Path
def edit(path, old, new, minimum=1):
    p=Path(path)
    s=p.read_bytes()
    needle=old.encode()
    replace=new.encode()
    if s.count(needle)<minimum and '\r\n'.encode() in s:
        needle=old.replace('\n','\r\n').encode()
        replace=new.replace('\n','\r\n').encode()
    assert s.count(needle)==minimum,(p,s.count(needle),minimum)
    p.write_bytes(s.replace(needle,replace))
def interface(prefix=''):
    edit(prefix+'runtime/vk.h',
         'int vk_mem_span_record_input(const VkMemSpanCapture *, const VkMemSpan *);',
         'int vk_mem_span_record_input(VkMemSpanCapture *, const VkMemSpan *);')
    path=prefix+'runtime/vk_memory.c'
    edit(path,'    int native_input;','    int native_input, input_recorded;')
    edit(path,
'''int vk_mem_span_record_input(const VkMemSpanCapture *capture, const VkMemSpan *selected) {
    if (!capture || !capture->native_input) return 0;
    if (capture->mirror_incarnation) return span_record_mirror_input(capture, selected);
    plat_mutex_lock_shared(&pool_lock);''',
'''int vk_mem_span_record_input(VkMemSpanCapture *capture, const VkMemSpan *selected) {
    if (!capture || !capture->native_input) return 0;
    if (capture->mirror_incarnation)
        return capture->input_recorded = span_record_mirror_input(capture, selected);
    plat_mutex_lock_shared(&pool_lock);''')
    edit(path,
'''    int current = span_capture_match(capture, selected);
    if (current && capture->window->smap && !capture->window->stouched) shadow_touch(capture->window);
    plat_mutex_unlock_shared(&pool_lock);
    return current;''',
'''    int current = span_capture_match(capture, selected);
    if (current && capture->window->smap && !capture->window->stouched) shadow_touch(capture->window);
    plat_mutex_unlock_shared(&pool_lock);
    return capture->input_recorded = current;''')
    edit(path,
         '    if (!owned || !*owned || !(*owned)->native_input) return (VkMemInputProvider){0};',
         '    if (!owned || !*owned || !(*owned)->input_recorded) return (VkMemInputProvider){0};')
    path=prefix+'runtime/vk_exec_draw.c'
    edit(path,'static void graphics_record_input_provider(VkExec *ex, VkMemSpanCapture **hold) {',
         'void graphics_record_input_provider(VkExec *ex, VkMemSpanCapture **hold) {')
    if prefix:
        edit(path,'static void graphics_record_input_provider(VkExec *, VkMemSpanCapture **);\n','')
    edit(path,'graphics_record_input_provider','vk_exec_record_native_input_provider',4 if prefix else 3)
interface()
interface('build/private-storage-spans/')
edit('runtime/vk_exec.h','void vk_exec_draw_new_cb(void);','''void vk_exec_draw_new_cb(void);
// Transfer a native span after successful record_input at the operation's original position.
// The actual command batch owns its allocation until completion or confirmed cancellation.
void vk_exec_record_native_input_provider(VkExec *, VkMemSpanCapture **);''')
edit('tests/indirect_span_capture_check.py',
     'provider = draw.index("static void graphics_record_input_provider(")',
     'provider = draw.index("void vk_exec_record_native_input_provider(")')
edit('tests/indirect_span_capture_check.py',
'''    assert(physical.refs==25&&window.refs==25&&exact.avail==size);
    for(int i=1;i<24;i++)vk_mem_span_capture_release(&inputs[i]);''',
'''    assert(physical.refs==25&&window.refs==25&&exact.avail==size);
    assert(!vk_mem_span_take_input_provider(&inputs[0]).pool&&inputs[0]); // Cannot adopt before record validation.
    for(int i=1;i<24;i++)vk_mem_span_capture_release(&inputs[i]);''')
edit('tests/ordered_graphics_feedback_check.py','graphics_record_input_provider','vk_exec_record_native_input_provider')
edit('build/private-storage-spans/tests/resource_effect_storage_check.py',
     'graphics_record_input_provider','vk_exec_record_native_input_provider')
