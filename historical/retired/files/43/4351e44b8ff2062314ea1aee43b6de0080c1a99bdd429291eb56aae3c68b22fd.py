from pathlib import Path
d=Path('build/private-buffer-source/runtime')
def edit(name,fn):
    p=d/name
    p.write_text(fn(p.read_text()))
def one(s,a,b):
    assert s.count(a)==1, (a,s.count(a))
    return s.replace(a,b)
def header(s):
    a='''// Prepare an exact buffer binding where recording cannot select an alternative mirror.
RcRegistryResult vk_mem_span_native_input(uint64_t address, uint64_t size, int clamp, VkMemSpan *,
                                          VkMemSpanCapture **);
int vk_mem_span_record_input(const VkMemSpanCapture *, const VkMemSpan *);
void *vk_mem_span_take_input_provider(VkMemSpanCapture **); // retained native provider, released by batch'''
    b='''// Select an exact established native input. Optional mirror creation stays in compatibility.
RcRegistryResult vk_mem_span_native_input(uint64_t address, uint64_t size, int clamp, VkMemSpan *,
                                          VkMemSpanCapture **);
int vk_mem_span_record_input(const VkMemSpanCapture *, const VkMemSpan *);
typedef struct { void *pool; uint64_t mirror_incarnation; } VkMemInputProvider;
VkMemInputProvider vk_mem_span_take_input_provider(VkMemSpanCapture **);
void vk_mem_input_provider_release(VkMemInputProvider);'''
    return one(s,a,b)
def draw(s):
    s=s.replace('direct_index','exact_index')
    s=one(s,'    void **input_providers;    // native allocations referenced by recorded vertex/index bindings',
          '    VkMemInputProvider *input_providers; // native allocations referenced by recorded vertex/index bindings')
    s=one(s,'vk_mem_recorded_provider_release(r->input_providers[i]);','vk_mem_input_provider_release(r->input_providers[i]);')
    a='''    void *provider = vk_mem_span_take_input_provider(hold);
    if (!provider) rt_fatal("vk: recorded graphics binding had no owned native provider");
    for (int i = 0; i < resources->ninput_providers; i++) {
        if (resources->input_providers[i] != provider) continue;
        vk_mem_recorded_provider_release(provider);'''
    b='''    VkMemInputProvider provider = vk_mem_span_take_input_provider(hold);
    if (!provider.pool) rt_fatal("vk: recorded graphics binding had no owned native provider");
    for (int i = 0; i < resources->ninput_providers; i++) {
        const VkMemInputProvider *old = &resources->input_providers[i];
        if (old->pool != provider.pool || old->mirror_incarnation != provider.mirror_incarnation) continue;
        vk_mem_input_provider_release(provider);'''
    return one(s,a,b)
edit('vk.h',header)
edit('vk_exec_draw.c',draw)
