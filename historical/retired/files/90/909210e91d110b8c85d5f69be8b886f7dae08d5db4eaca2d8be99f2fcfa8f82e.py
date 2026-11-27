from pathlib import Path
import difflib,hashlib,json
stage=Path('build/private-pool-index-input/shared-on-3f52161d')
base=Path('D:/NX2NaviPrivateDiagnostics/resource-path-checkpoints/diagnostic-next7-finite-pool-broad-fallback/archived-input/runtime')
path='vk_exec_draw.c'
raw=(base/path).read_bytes()
a=raw.decode().replace('\r\n','\n')
s=a
def once(x,y):
 global s
 assert s.count(x)==1,(s.count(x),x)
 s=s.replace(x,y,1)
once("""typedef struct {
    const GfxShaderRes *resource;
    p_bind_buf bound;
    VkDescriptorBufferInfo descriptor;""","""typedef struct PoolIndexInput {
    const GfxShaderRes *resource;
    struct PoolIndexInput *source;
    p_bind_buf bound;
    VkDescriptorBufferInfo descriptor;""")
once("""static int pool_index_storage_capture(VkExec *ex, RcRegistryPosition read, PoolIndexInput *input) {""","""static PoolIndexInput *pool_index_storage_alias(PoolIndexInputs *inputs, const PoolIndexInput *input) {
    for (uint32_t i = 0; i < inputs->count; i++) {
        PoolIndexInput *bound = &inputs->values[i];
        if (bound->kind == POOL_INDEX_STORAGE && bound->native &&
            bound->span.buffer == input->span.buffer && bound->span.alloc == input->span.alloc &&
            bound->span.offset == input->span.offset && bound->descriptor.range == input->descriptor.range)
            return bound->source ? bound->source : bound;
    }
    return NULL;
}

static int pool_index_storage_capture(VkExec *ex, RcRegistryPosition read, PoolIndexInputs *inputs,
                                      PoolIndexInput *input) {""")
once("""    input->descriptor.range = size;
    int cpu_visible = vk_mem_span_input_cpu_visible(input->native);""","""    input->descriptor.range = size;
    input->source = pool_index_storage_alias(inputs, input);
    if (input->source) {
        pool_index_trace(read, "shared-provider", 1, input, input->source->stage);
        return 1;
    }
    int cpu_visible = vk_mem_span_input_cpu_visible(input->native);""")
once("""            valid = pool_index_storage_capture(ex, draw->read_position, input);""","""            valid = pool_index_storage_capture(ex, draw->read_position, inputs, input);""")
once("""    if (!pool_index_input_current(ex, draw->read_position, input)) return 0;
    if (input->kind == POOL_INDEX_C0) {""","""    if (!pool_index_input_current(ex, draw->read_position, input)) return 0;
    if (input->source) {
        input = input->source;
        if (!pool_index_input_current(ex, draw->read_position, input)) return 0;
    }
    if (input->kind == POOL_INDEX_C0) {""")
once("""        int valid = pool_index_input_current(ex, draw->read_position, input);
        if (!valid) {""","""        int valid = pool_index_input_current(ex, draw->read_position, input);
        if (input->source) {
            input = input->source;
            valid = valid && pool_index_input_current(ex, draw->read_position, input);
        }
        if (!valid || !input->descriptor.buffer) {""")
# The owner of a computed mask is the same set of immutable input bindings.
once("""    if (draw->pool_indices.count && !rc_registry_position_compare(draw->pool_index_read,read) &&""","""    if (draw->pool_index_inputs && draw->pool_indices.count &&
        !rc_registry_position_compare(draw->pool_index_read,read) &&""")
(stage/path).write_text(s,newline='\n')
patch=''.join(difflib.unified_diff(a.splitlines(keepends=True),s.splitlines(keepends=True),"a/runtime/"+path,"b/runtime/"+path)).encode()
(stage/'reviewed.patch').write_bytes(patch)
(stage/'hashes.json').write_text(json.dumps({'patch':hashlib.sha256(patch).hexdigest(),'input':hashlib.sha256(raw).hexdigest(),
    'output':hashlib.sha256((stage/path).read_bytes()).hexdigest()},indent=2)+'\n')
