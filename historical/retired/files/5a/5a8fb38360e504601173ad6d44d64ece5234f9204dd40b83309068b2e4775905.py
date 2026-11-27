from pathlib import Path
p=Path('build/private-gpa-definite/stage_provider.py')
s=p.read_text()
old="""    uint64_t primary[GPA_DEFINITE_SPANS], twin[GPA_DEFINITE_SPANS];
    for (uint32_t i = 0; i < count; i++) {
        const VkGpaEffectRange range = ranges[i];
        if (i >= scope->count || range.addr != scope->ranges[i].lo ||
            range.size != scope->ranges[i].hi - scope->ranges[i].lo) goto refuse;
"""
new="""    uint64_t primary[GPA_DEFINITE_SPANS], twin[GPA_DEFINITE_SPANS];
    uint64_t remaining = GPA_DEFINITE_RANGES * sizeof(uint32_t);
    for (uint32_t i = 0; i < count; i++) {
        const VkGpaEffectRange range = ranges[i];
        if (!range.size || range.size > remaining || ((range.addr | range.size) & 3) ||
            i >= scope->count || range.addr != scope->ranges[i].lo ||
            range.size != scope->ranges[i].hi - scope->ranges[i].lo) goto refuse;
        remaining -= range.size;
"""
assert s.count(old)==1
p.write_text(s.replace(old,new))
