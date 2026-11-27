from pathlib import Path
p=Path('build/private-optional-mirror/runtime/vk_memory.c')
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('enum { MR_BUDGET, MR_UNTRACKED, MR_OVERLAP, MR_ALLOC, MR_N };',
    'enum { MR_BUDGET, MR_UNTRACKED, MR_OVERLAP, MR_ALLOC, MR_GPA_PROJECTION, MR_N };')
a='''    for (; n < nv && freed < need; n++) {
        PoolRec *r = v[n];
        idle_for[n] = msub - r->acc_sub;
        mem_lazy_release(r->import_lo, r->import_hi - r->import_lo);   // what only the mirror holds comes down first
        mirror_forget(r);'''
b='''    for (int i = 0; i < nv && freed < need; i++) {
        PoolRec *r = v[i];
        mem_lazy_release(r->import_lo, r->import_hi - r->import_lo);   // make the import current before GPA can read it
        if (r->gpa_rec) {
            uint32_t projected = vk_gpa_remap_exact(r->import_lo, r->import_hi, r->gpa_rec, r->buf,
                                                    r->import_lo, 0, r->gpa_host_coherent, NULL);
            if (!projected) continue;
            r->gpa_rec = projected;
        }
        idle_for[n] = msub - r->acc_sub;
        mirror_forget(r);'''
one(a,b)
one('''        if (r->gpa_rec) r->gpa_rec = vk_gpa_remap_plain(r->import_lo, r->import_hi, r->gpa_rec, r->buf, r->import_lo,
                                                      r->gpa_host_coherent);
        freed += r->import_hi - r->import_lo;''',
    '''        freed += r->import_hi - r->import_lo;''')
a='''                   (unsigned long long)r->size, (r->import_hi - r->import_lo) / 1048576.0, idle_for[n], why);
    }
    plat_mutex_unlock(&pool_lock);'''
b='''                   (unsigned long long)r->size, (r->import_hi - r->import_lo) / 1048576.0, idle_for[n], why);
        n++;
    }
    plat_mutex_unlock(&pool_lock);'''
one(a,b)
a='''    if (r->mirror_incarnation == UINT64_MAX) rt_fatal("vk: pool mirror identity exhausted");
    r->mirror_incarnation++;'''
b='''    if (r->mirror_incarnation == UINT64_MAX) rt_fatal("vk: pool mirror identity exhausted");
    int twin = twin_wanted(r);
    if (r->gpa_rec) {
        uint32_t projected = vk_gpa_remap_exact(r->import_lo, r->import_hi, r->gpa_rec, buffer, r->import_lo,
                                                twin, twin && r->gpa_host_coherent, &twin);
        if (!projected) {
            if (verify_import) mem_read_release();
            plat_mutex_unlock(&pool_lock);
            resource_core_vma_destroy_buffer(vk_ctx()->vma, buffer, allocation);
            return refuse(r, MR_GPA_PROJECTION, "its complete device-address projection could not be installed");
        }
        r->gpa_rec = projected;
    }
    r->mirror_incarnation++;'''
one(a,b)
one('''    r->twin = (uint8_t)twin_wanted(r);''','''    r->twin = (uint8_t)twin;''')
one('''    if (r->gpa_rec)
        r->gpa_rec = r->twin ? vk_gpa_remap(r->import_lo, r->import_hi, r->gpa_rec, r->mbuf, r->import_lo, r->gpa_host_coherent)
                             : vk_gpa_remap_plain(r->import_lo, r->import_hi, r->gpa_rec, r->mbuf, r->import_lo, 0);
    range_add(&pend''','''    range_add(&pend''')
one('''"%lld, overlapping %lld, failed %lld; per frame: submits %.2f, syncs %.1f, upload %.3f MiB in %.1f ranges, "''',
    '''"%lld, overlapping %lld, failed %lld, GPA projection %lld; per frame: submits %.2f, syncs %.1f, upload %.3f MiB in %.1f ranges, "''')
one('''(long long)m_refused_n[MR_ALLOC], a.subs / f, a.syncs / f, a.upload_bytes / f / M, a.upload_copies / f,''',
    '''(long long)m_refused_n[MR_ALLOC], (long long)m_refused_n[MR_GPA_PROJECTION], a.subs / f, a.syncs / f,
           a.upload_bytes / f / M, a.upload_copies / f,''')
p.write_text(s)
