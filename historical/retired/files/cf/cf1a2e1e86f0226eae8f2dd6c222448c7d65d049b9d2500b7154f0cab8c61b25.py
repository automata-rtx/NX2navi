from pathlib import Path
d=Path('build/private-optional-mirror/tests')
p=d/'gpa_check.c'
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
one('int main(void) {','''static void partial_remap_refuses(void) {
    const uint64_t lo = UINT64_C(0x4e01234000), page = 4096, hi = lo + 3 * page;
    VkBuffer original = new_buf(), overlay = new_buf(), proposed = new_buf();
    uint32_t old = vk_gpa_map(lo, hi, original, lo, 0, NULL, 0);
    uint32_t other = vk_gpa_map(lo + page, lo + 2 * page, overlay, lo + page, 0, NULL, 0);
    CHECK(old && other && old != other, "projected import and its overlapping neighbor");
    int twin = -1;
    CHECK(!vk_gpa_remap_exact(lo, hi, old, proposed, lo, 1, 0, &twin) && !twin,
          "overlapping page rejects the whole mirror installation");
    expect(lo, lo + page, original, lo, "first original page survives refusal");
    expect(lo + page, lo + 2 * page, overlay, lo + page, "unrelated mapping survives refusal");
    expect(lo + 2 * page, hi, original, lo, "last original page survives refusal");
    vk_gpa_unmap(lo + page, lo + 2 * page, other, NULL);
    CHECK(!vk_gpa_remap_exact(lo, hi, old, proposed, lo, 1, 0, &twin),
          "a missing page also blocks the whole promotion");
    expect(lo, lo + page, original, lo, "original mapping survives the hole");
    expect(lo + page, lo + 2 * page, VK_NULL_HANDLE, 0, "unmapped byte stays unmapped");
    vk_gpa_unmap(lo, hi, old, NULL);
    gpu_done();
}

int main(void) {''')
one('''    ordered_prefix();

    // a buffer over three''','''    ordered_prefix();
    partial_remap_refuses();

    // a buffer over three''')
one('''    r0 = vk_gpa_remap(a0, a1, r0, m0, a0, 1);
    expect''','''    int twin = 0;
    uint32_t mirrored = vk_gpa_remap_exact(a0, a1, r0, m0, a0, 1, 1, &twin);
    CHECK(mirrored && mirrored != r0 && twin, "the full mirror has a new live record and an import twin");
    r0 = mirrored;
    expect''')
one('''    r0 = vk_gpa_remap_plain(a0, a1, r0, b0, a0, 1);
    expect''','''    r0 = vk_gpa_remap_exact(a0, a1, r0, b0, a0, 0, 1, &twin);
    CHECK(r0 && r0 != mirrored && !twin, "complete reverse projection restores the import");
    expect''')
p.write_text(s)
p=d/'mirror_preparation_progress_check.py'
s=p.read_text()
one('MR_BUDGET,MR_UNTRACKED,MR_OVERLAP,MR_ALLOC,MR_N,','MR_BUDGET,MR_UNTRACKED,MR_OVERLAP,MR_ALLOC,MR_GPA_PROJECTION,MR_N,')
one('''static int host_mapping_current=1,host_held,lose_host_during_create;''',
    '''static int host_mapping_current=1,host_held,lose_host_during_create,deny_projection;''')
a='''static unsigned vk_gpa_remap(uint64_t lo,uint64_t hi,unsigned old,VkBuffer buf,uint64_t at,int visible){
    assert(pool_lock&&lo==at&&hi-lo==4096&&old==1&&buf==17&&visible);remaps++;return 2;
}
static unsigned vk_gpa_remap_plain(uint64_t lo,uint64_t hi,unsigned old,VkBuffer buf,uint64_t at,int visible){
    (void)lo;(void)hi;(void)old;(void)buf;(void)at;(void)visible;abort();
}'''
b='''static unsigned vk_gpa_remap_exact(uint64_t lo,uint64_t hi,unsigned old,VkBuffer buf,uint64_t at,int keep,int visible,
                                   int *uses_twin){
    assert(pool_lock&&lo==at&&hi-lo==4096&&old==1&&buf==17&&keep&&visible&&uses_twin);
    *uses_twin=!deny_projection;
    if (deny_projection) return 0;
    remaps++;return 2;
}'''
one(a,b)
one('''    assert(attempts==5&&copies==2&&remaps==2&&nm==2&&exact.mstate==MS_ON&&!host_held);
    select_pool(&fresh);''','''    assert(attempts==5&&copies==2&&remaps==2&&nm==2&&exact.mstate==MS_ON&&!host_held);

    PoolRec projection_refused=make_pool();
    projection_refused.host_backing=&projection_refused;
    select_pool(&projection_refused);
    deny_projection=1;msub++;
    mirror_attempt_locked(&projection_refused,1);
    assert(attempts==6&&destructions==3&&projection_refused.mstate==MS_REFUSED&&!projection_refused.mbuf);
    assert(projection_refused.gpa_rec==1&&!projection_refused.mirror_incarnation&&!host_held);
    assert(copies==2&&remaps==2&&nm==2); // No new native upload after a refused projection.
    deny_projection=0;
    select_pool(&fresh);''')
one('''    demand(&after,1);assert(attempts==6&&!after.mbuf&&!mirror_pressure_first);''',
    '''    demand(&after,1);assert(attempts==7&&!after.mbuf&&!mirror_pressure_first);''')
p.write_text(s)
