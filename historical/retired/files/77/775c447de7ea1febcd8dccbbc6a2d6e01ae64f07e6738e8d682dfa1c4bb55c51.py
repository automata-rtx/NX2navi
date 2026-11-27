from pathlib import Path
d=Path('build/private-storage-spans/runtime')
p=d/'vk.h'
s=p.read_text()
marker='void vk_mem_gpu_pending(uint64_t addr, uint64_t size);'
assert s.count(marker)==1
p.write_text(s.replace(marker,marker+'\nvoid vk_mem_gpu_pending_span(const VkMemSpan *, uint64_t address, uint64_t size);'))
p=d/'vk_memory.c'
s=p.read_text()
a='''void vk_mem_gpu_pending(uint64_t addr, uint64_t size) {
    if (!shadow_on || !size) return;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *e = pidx_find(&pool_index, addr, size);
    PoolRec *r = e ? e->buf : NULL;
    plat_mutex_lock(&shadow_lock);
    if (r && r->smap && addr >= r->import_lo && addr + size <= r->import_hi)
        for (uint64_t pg = addr & ~(SB_PAGE - 1); pg < addr + size; pg += SB_PAGE) sbase_make(r, pg);
    plat_mutex_unlock(&shadow_lock);
    plat_mutex_unlock_shared(&pool_lock);
}'''
b='''static void shadow_pending_pool(PoolRec *pool, uint64_t address, uint64_t size) {
    if (!pool || !pool->smap || address < pool->import_lo || address >= pool->import_hi ||
        size > pool->import_hi - address) return;
    plat_mutex_lock(&shadow_lock);
    for (uint64_t page = address & ~(SB_PAGE - 1); page < address + size; page += SB_PAGE) sbase_make(pool, page);
    plat_mutex_unlock(&shadow_lock);
}

void vk_mem_gpu_pending(uint64_t addr, uint64_t size) {
    if (!shadow_on || !size) return;
    plat_mutex_lock_shared(&pool_lock);
    const pidx_ent *entry = pidx_find(&pool_index, addr, size);
    shadow_pending_pool(entry ? entry->buf : NULL, addr, size);
    plat_mutex_unlock_shared(&pool_lock);
}

void vk_mem_gpu_pending_span(const VkMemSpan *span, uint64_t address, uint64_t size) {
    // The actual command batch already owns this provider; there is no live VA lookup.
    if (shadow_on && size && span && span->pool) shadow_pending_pool(span->pool, address, size);
}'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
p=d/'vk_exec_draw.c'
s=p.read_text()
a='''    vk_mem_gpu_pending(addr, size);
}

static void note_written'''
b='''    if (captured) vk_mem_gpu_pending_span(span, addr, size);
    else vk_mem_gpu_pending(addr, size);
}

static void note_written'''
assert s.count(a)==1
p.write_text(s.replace(a,b))
