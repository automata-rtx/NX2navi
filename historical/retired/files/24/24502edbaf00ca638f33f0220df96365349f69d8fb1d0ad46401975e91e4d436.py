from pathlib import Path
p=Path('build/private-storage-spans/tests/indirect_span_capture_check.py')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
a='''protected_end = source.index("static uint32_t copy_pool_host_intervals(", protected)'''
b='''protected_end = source.index("uint32_t vk_mem_span_input_intervals(", protected)
input_mapping = protected_end
input_mapping_end = source.index("static uint32_t copy_pool_host_intervals(", input_mapping)'''
one(a,b)
one('''    VkMemSpanCapture *span=vk_mem_span_capture(read,bytes,&selected);
    assert(span&&imported.refs==2);''',
    '''    VkMemSpanCapture *span=vk_mem_span_capture(read,bytes,&selected);
    assert(span&&imported.refs==2);
    VkMemSpanCapture *storage_inputs=NULL;
    VkMemSpan exact={0};
    assert(vk_mem_span_native_input(read,bytes,0,&exact,&storage_inputs)==RC_REGISTRY_OK);
    assert(vk_mem_span_input_cpu_visible(storage_inputs));
    RcInterval *input_intervals=NULL;
    assert(vk_mem_span_input_intervals(storage_inputs,read+2,bytes-3,&input_intervals)==2);
    assert(input_intervals[0].address==read+2&&input_intervals[0].range.offset==3*page-1&&
           input_intervals[1].range.offset==0&&input_intervals[1].range.size==2);
    free(input_intervals);
    vk_mem_span_capture_release(&storage_inputs);''')
one('''    assert(physical.refs==25&&window.refs==25&&exact.avail==size);
    assert(!vk_mem_span_take_input_provider(&inputs[0]).pool&&inputs[0]); // Cannot adopt before record validation.''',
    '''    assert(physical.refs==25&&window.refs==25&&exact.avail==size);
    RcInterval *device_intervals=NULL;
    assert(!vk_mem_span_input_cpu_visible(inputs[0]));
    assert(vk_mem_span_input_intervals(inputs[0],args+2,size-2,&device_intervals)==2);
    assert(device_intervals[0].address==args+2&&device_intervals[0].range.offset==page-2&&
           device_intervals[1].range.offset==page&&device_intervals[1].range.size==size-4);
    free(device_intervals);
    assert(!vk_mem_span_take_input_provider(&inputs[0]).pool&&inputs[0]); // Cannot adopt before record validation.''')
# The new positive import selection does a read-only lookup before the device test.
one('''    assert(lookups==24); // Exact record path never resolves guest VA again.''',
    '''    assert(lookups==25); // Exact record path never resolves guest VA again.''')
one('''host_write[slice_start:slice_end] + "\\n" + source[protected:protected_end] + lookup +''',
    '''host_write[slice_start:slice_end] + "\\n" +
                 source[protected:protected_end] + source[input_mapping:input_mapping_end] + lookup +''')
p.write_text(s)
