from pathlib import Path
d=Path('build/private-optional-mirror/runtime')
p=d/'vk_gpa.c'
s=p.read_text()
def one(a,b):
    global s
    assert s.count(a)==1,(a,s.count(a))
    s=s.replace(a,b)
a='''static void authority_map(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible,
                          const RcInterval *source, uint32_t count) {
    RcInterval *host = count ? calloc(count, sizeof *host) : NULL;
    if (host) memcpy(host, source, count * sizeof *host);
    else count = 0;
    G.authority[rec]'''
b='''static void authority_map_owned(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible,
                                 RcInterval *host, uint32_t count) {
    G.authority[rec]'''
one(a,b)
marker='static void write_scope_alias_pages(VkGpaWriteScope *scope);'
one(marker,'''static void authority_map(uint32_t rec, uint64_t lo, uint64_t hi, int cpu_visible,
                          const RcInterval *source, uint32_t count) {
    RcInterval *host = count ? calloc(count, sizeof *host) : NULL;
    if (host) memcpy(host, source, count * sizeof *host);
    authority_map_owned(rec, lo, hi, cpu_visible, host, host ? count : 0);
}

'''+marker)
start=s.index('static uint32_t remap(')
end=s.index('void vk_gpa_report(void)',start)
s=s[:start]+'''uint32_t vk_gpa_remap_exact(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo,
                            int keep_twin, int cpu_visible_after_fence, int *uses_twin) {
    if (uses_twin) *uses_twin = 0;
    if (!old_rec || !buf || (lo & 4095) || (hi & 4095) || lo >= hi || !vk_gpa_on()) return 0;
    uint64_t dev = vk_gpa_device_address(buf);
    if (!dev) return 0;
    uint64_t p0 = lo >> PAGE_SHIFT, p1 = hi >> PAGE_SHIFT;
    if (p1 > (uint64_t)L1_N * L2_N) return 0;
    plat_mutex_lock(&gpa_lock);
    if (old_rec >= G.nrec || G.aliases[old_rec].alias || G.authority[old_rec].lo != lo ||
        G.authority[old_rec].hi != hi) {
        plat_mutex_unlock(&gpa_lock);
        return 0;
    }
    for (uint64_t page = p0; page < p1; page++) {
        uint32_t word = page_word(page, 0);
        if (!word || G.cpu[word] != old_rec) {
            plat_mutex_unlock(&gpa_lock);
            return 0;
        }
    }

    // Neither missing pages nor metadata/record pressure may replace a subset of the live import.
    uint32_t count = G.authority[old_rec].host_count;
    RcInterval *host = count ? calloc(count, sizeof *host) : NULL;
    if (count && !host) { plat_mutex_unlock(&gpa_lock); return 0; }
    if (host) memcpy(host, G.authority[old_rec].host, count * sizeof *host);
    static int twins = -1;
    if (twins < 0) { const char *e = cfg_get("NX2NAVI_GPA_TWIN"); twins = !(e && !strcmp(e, "0")); }
    int twin = keep_twin && twins;
    uint32_t offset = REC_WORD + old_rec * REC_WORDS;
    uint64_t delta = twin ? (uint64_t)G.cpu[offset] | (uint64_t)G.cpu[offset + 1] << 32 : dev - buf_lo;
    uint32_t record = rec_alloc(dev - buf_lo, delta);
    if (!record) {
        free(host);
        plat_mutex_unlock(&gpa_lock);
        return 0;
    }
    authority_map_owned(record, lo, hi, cpu_visible_after_fence && (!keep_twin || twin), host, count);
    uint32_t retired = 0;
    for (uint64_t page = p0; page < p1; page++) page_put(page_word(page, 0), record, &retired);
    plat_mutex_unlock(&gpa_lock);
    retire_virtual_records(retired);
    vk_completion_add(vk_sync_issued() + 1, rec_free_cb, (void *)(uintptr_t)old_rec);
    if (uses_twin) *uses_twin = twin;
    return record;
}

'''+s[end:]
p.write_text(s)
p=d/'vk_gpa.h'
s=p.read_text()
start=s.index('// Moves the pages of')
end=s.index('// A physical-store command',start)
s=s[:start]+'''// Replace one whole import projection, optionally retaining the original import as its write twin.
// Return the new record on success or zero with the old projection intact. Caller owns native queue ordering.
uint32_t vk_gpa_remap_exact(uint64_t lo, uint64_t hi, uint32_t old_rec, VkBuffer buf, uint64_t buf_lo,
                            int keep_twin, int cpu_visible_after_fence, int *uses_twin);
'''+s[end:]
p.write_text(s)
