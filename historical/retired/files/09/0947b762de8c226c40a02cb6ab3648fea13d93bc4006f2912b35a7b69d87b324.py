from pathlib import Path
p=Path('build/private-index-effect/runtime/vk_exec_draw.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('''    uint32_t vertex_lo,vertex_hi;
    int index_captured;
    uint64_t index_addr;''',
    '''    uint32_t vertex_lo,vertex_hi;
    int index_captured;
    uint64_t index_addr;
    RcInterval *index_mapping;
    uint32_t index_extents;''')
marker='static int effect_capture_indices(EffectDeclaration *d,VkExec *ex,const p_draw_idx *draw) {'
one(marker,'''// Effect evaluation needs stable CPU bytes, a stronger requirement than binding this GPU input.
static int effect_index_protected(const VkExecGraphicsDraw *graphics, uint64_t address, uint64_t size,
                                  RcRegistryPosition position, uint8_t *destination) {
    uint64_t first = address & ~((1ull << 21) - 1), end = address + size;
    for (uint64_t page = first; page < end; page += 1ull << 21)
        if (!mem_freeze(page)) return 0;
    uint64_t protection = mem_protection_serial();
    if (!protection) return 0;
    for (uint64_t page = first; page < end; page += 1ull << 21)
        if (!mem_frozen_stable(page)) return 0;
    VkExecHostInputRead input = {0};
    if (vk_exec_host_input_begin(graphics->index_hold, &graphics->index, address, size, position, &input) !=
        VK_EXEC_HOST_INPUT_READY) return 0;
    memcpy(destination, input.bytes, (size_t)size);
    return vk_exec_host_input_finish(&input) == VK_EXEC_HOST_INPUT_READY &&
        mem_protection_range_unchanged(address, size, protection);
}

'''+marker)
a='''    VkBuffer buffer;VkDeviceSize offset;uint8_t *copy=scratch(ex,bytes,&buffer,&offset);memcpy(copy,src,(size_t)bytes);
    int valid=snapped?vk_usnap_lease_valid_at(&lease,read):mem_mapping_range_unchanged(addr,bytes,mapping) && mem_protection_range_unchanged(addr,bytes,protection);
    if(held)mem_read_release();
    if(!valid || authority!=rc_registry_authority_epoch(rc_registry_runtime()) ||
       rc_registry_read_range_at(rc_registry_runtime(),range,read)!=RC_REGISTRY_OK)return 0;'''
b='''    VkBuffer buffer;VkDeviceSize offset;uint8_t *copy=scratch(ex,bytes,&buffer,&offset);memcpy(copy,src,(size_t)bytes);
    int valid=snapped?vk_usnap_lease_valid_at(&lease,read):mem_mapping_range_unchanged(addr,bytes,mapping) && mem_protection_range_unchanged(addr,bytes,protection);
    if(held)mem_read_release();
    if(!valid || authority!=rc_registry_authority_epoch(rc_registry_runtime()) ||
       rc_registry_read_range_at(rc_registry_runtime(),range,read)!=RC_REGISTRY_OK)return 0;
    *descriptor = (VkDescriptorBufferInfo){buffer, offset, bytes};
    *captured = copy;
    return 1;'''
one(a,b)
i=s.index(marker)
j=s.index('    RcSourceRange range={1,addr,bytes};',i)
k=s.index('    uint32_t lo=UINT32_MAX,hi=0;int found=0;',j)
legacy=s[j:k-1]
head='''static int effect_index_compatibility(VkExec *ex, uint64_t addr, uint64_t bytes, RcRegistryPosition read,
                                      VkDescriptorBufferInfo *descriptor, const uint8_t **captured) {
'''
original_head=s[i:j]
new='''    if (!addr || bytes > UINT64_MAX - addr) return 0;
    const VkExecGraphicsDraw *graphics = graphics_current;
    int exact = graphics && !graphics->compatibility && graphics->exact_index;
    RcInterval *intervals = NULL;
    uint32_t count = 0;
    uint8_t *owned = NULL;
    const uint8_t *copy;
    VkDescriptorBufferInfo descriptor;
    if (exact) {
        if (!graphics->index_hold || !vk_mem_span_input_cpu_visible(graphics->index_hold) ||
            rc_registry_position_compare(graphics->read_position, read)) return 0;
        count = vk_mem_span_input_intervals(graphics->index_hold, addr, bytes, &intervals);
        owned = count ? malloc((size_t)bytes) : NULL;
        if (!owned || !effect_index_protected(graphics, addr, bytes, read, owned)) {
            free(intervals);
            free(owned);
            return 0;
        }
        copy = owned;
    } else if (!effect_index_compatibility(ex, addr, bytes, read, &descriptor, &copy)) {
        return 0;
    }
'''
s=s[:i]+head+legacy+'\n}\n\n'+original_head+new+s[k:]
one('''        if(vertex<0 || vertex>UINT32_MAX)return 0;
        if((uint32_t)vertex<lo)lo=(uint32_t)vertex;if((uint32_t)vertex>hi)hi=(uint32_t)vertex;found=1;
    }
    if(!found)return 0;
    d->indices=(VkDescriptorBufferInfo){buffer,offset,bytes};d->vertex_lo=lo;d->vertex_hi=hi;d->index_captured=1;d->index_addr=addr;return 1;''',
    '''        if (vertex < 0 || vertex > UINT32_MAX) {
            found = 0;
            break;
        }
        if((uint32_t)vertex<lo)lo=(uint32_t)vertex;if((uint32_t)vertex>hi)hi=(uint32_t)vertex;found=1;
    }
    if (!found) {
        free(intervals);
        free(owned);
        return 0;
    }
    if (exact) {
        VkBuffer buffer;
        VkDeviceSize offset;
        memcpy(scratch(ex, bytes, &buffer, &offset), copy, (size_t)bytes);
        free(owned);
        descriptor = (VkDescriptorBufferInfo){buffer, offset, bytes};
    }
    d->indices = descriptor;
    d->index_mapping = intervals;
    d->index_extents = count;
    d->vertex_lo = lo;
    d->vertex_hi = hi;
    d->index_captured = 1;
    d->index_addr = addr;
    return 1;''')
marker='static void effect_validate_command_inputs(EffectDeclaration *d) {'
one(marker,'''static int effect_captured_mapping_clear(const EffectDeclaration *declaration, const RcInterval *mapped,
                                         uint32_t count, uint64_t size) {
    for (uint32_t i = 0; i < count && size; i++) {
        RcSourceRange range = mapped[i].range;
        if (range.size > size) range.size = size;
        if (!resource_effects_read_allowed_range(declaration->commands, range)) return 0;
        size -= range.size;
    }
    return 1;
}

'''+marker)
a='''            uint64_t size = v->descriptor.range;
            for (uint32_t j = 0; j < v->mapped_count && size; j++) {
                RcSourceRange range = v->mapped[j].range;
                if (range.size > size) range.size = size;
                size -= range.size;
                if (!resource_effects_read_allowed_range(d->commands, range)) compatible = 0;
            }'''
b='''            if (!effect_captured_mapping_clear(d, v->mapped, v->mapped_count, v->descriptor.range)) compatible = 0;'''
one(a,b)
one('''    if(d->index_captured && !effect_command_input_clear(d,d->index_addr,d->indices.range))compatible=0;''',
    '''    if (d->index_captured && (!effect_command_input_clear(d, d->index_addr, d->indices.range) ||
        !effect_captured_mapping_clear(d, d->index_mapping, d->index_extents, d->indices.range))) compatible = 0;''')
one('''    free(d->gpa_effects);free(d->images);free(d->fallback);''',
    '''    free(d->index_mapping);
    free(d->gpa_effects);free(d->images);free(d->fallback);''')
p.write_text(s)
