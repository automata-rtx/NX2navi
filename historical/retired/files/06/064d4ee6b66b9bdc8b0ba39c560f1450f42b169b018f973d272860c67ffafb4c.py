"""Keep each named or compatibility descriptor set immutable while a part holds it."""


def draw(text, replace):
    text = replace(text,
        '// Capture the original authored version and the effective sampler policy at the real binding. Held\n'
        '// descriptor sets are immutable on the sampler side, including while a worker or held queue part is open.',
        '// Capture the original selected images and sampler policy at the real binding. A held set keeps\n'
        '// both projections unchanged while recording or queued parts can use it.')
    text = replace(text,
        '        int changing_image = named.cut ? !named_current : named_table.installed;',
        '''        const int changing_image = named.cut ? !named_current : named_table.installed || !pool_current();''')
    text = replace(text,
        '''        if (!same || (PL.sealed && (!matching || (named.cut ? !named_current : !pool_current()))) ||
                ((!matching || changing_image) && __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE))) {''',
        '''        if (!same || ((!matching || changing_image) && (PL.sealed ||
                __atomic_load_n(&sampler_sets[index].lease.users, __ATOMIC_ACQUIRE)))) {''')
    text = replace(text,
        '            if (index != PL.cur || !pool_group_set_current(ex->fence)) pool_sync(ex, index);',
        '''            if (index != PL.cur || !same || changing_image) pool_sync(ex, index);''')
    text = replace(text, '        uint64_t part = sampler_publication_bind(index, info, ex, named_images);',
                         '        uint64_t part = sampler_publication_bind(index, info, ex, 1);')
    text = replace(text,
        '''            if (!lk && pool_group_set_current(ex->fence)) {
                DrawCtx *cx = ex->dc ? ex->dc : dc;
                cx->pool_stats.group_current++;
            } else pool_sync(ex, PL.cur);
            vk_pool_view_publish(pool, PL.set, PL.cur_fence, PL.completed_generation, PL.kinds, pool_retry.count);''',
        '''            const int current = pool_group_set_current(ex->fence);
            const int writable = !__atomic_load_n(&sampler_sets[PL.cur].lease.users, __ATOMIC_ACQUIRE);
            if (current) {
                DrawCtx *cx = ex->dc ? ex->dc : dc;
                cx->pool_stats.group_current++;
            } else if (writable) pool_sync(ex, PL.cur);
            if (current || writable)
                vk_pool_view_publish(pool, PL.set, PL.cur_fence, PL.completed_generation, PL.kinds, pool_retry.count);''')
    return replace(text, '    uint64_t t0 = kern_now_ns(), f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);',
        '''    if (__atomic_load_n(&sampler_sets[PL.cur].lease.users, __ATOMIC_ACQUIRE))
        rt_fatal("vk: updating a leased compatibility descriptor set");
    uint64_t t0 = kern_now_ns(), f = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);''')
