from pathlib import Path
out=Path('build/resource-core-hybrid-renderer-fallbacks/offline')
header=out/'vk_fallback_report.h'
s=header.read_text()
s=s.replace('    uint32_t operation, format, width, height, depth, set, binding, cell, reason;', '''    uint32_t operation, format, width, height, depth, set, binding, cell, reason;
    uint32_t shader_stage;
    uint8_t shader_key[32], shader_status;''')
s=s.replace('typedef struct {\n    VkFallbackKind kind;', '''enum { VK_FALLBACK_SHADER_NONE, VK_FALLBACK_SHADER_DECLARED, VK_FALLBACK_SHADER_PENDING,
       VK_FALLBACK_SHADER_UNAVAILABLE, VK_FALLBACK_SHADER_UNKEYED };

typedef struct {
    VkFallbackKind kind;''')
header.write_text(s)

p=out/'vk_fallback_report.inc'
s=p.read_text()
s=s.replace('enum { VK_FALLBACK_ROWS = 48, VK_FALLBACK_REPORT_BYTES = 16384 };',
'''enum { VK_FALLBACK_ROWS = 48, VK_FALLBACK_INDEX = 128, VK_FALLBACK_REPORT_BYTES = 24576 };''')
s=s.replace('static VkFallbackRow fallback_rows[VK_FALLBACK_ROWS];',
'''static VkFallbackRow fallback_rows[VK_FALLBACK_ROWS];
static uint8_t fallback_index[VK_FALLBACK_INDEX];
static int fallback_report_mode;
static int fallback_report_enabled(void);''')
s=s.replace('a.set == b.set && a.binding == b.binding && a.cell == b.cell && a.reason == b.reason;',
'''a.set == b.set && a.binding == b.binding && a.cell == b.cell && a.reason == b.reason &&
        a.shader_stage == b.shader_stage && a.shader_status == b.shader_status &&
        !memcmp(a.shader_key, b.shader_key, sizeof a.shader_key);''')
s=s.replace('void vk_fallback_report_note(VkFallbackSite site, uint64_t scene, uint64_t ordinal) {',
'''static unsigned fallback_site_slot(const VkFallbackSite *site) {
    const uint32_t words[] = {site->kind, (uint32_t)site->program, (uint32_t)(site->program >> 32),
        site->operation, site->format, site->width, site->height, site->depth, site->set, site->binding,
        site->cell, site->reason, site->shader_stage, site->shader_status};
    uint32_t hash = 2166136261u;
    for (unsigned i=0; i<sizeof words/sizeof words[0]; ++i) hash=(hash^words[i])*16777619u;
    if (site->shader_status == VK_FALLBACK_SHADER_DECLARED)
        for (unsigned i=0; i<sizeof site->shader_key; ++i) hash=(hash^site->shader_key[i])*16777619u;
    return (hash ^ (hash >> 16)) & (VK_FALLBACK_INDEX - 1);
}

void vk_fallback_report_note(VkFallbackSite site, uint64_t scene, uint64_t ordinal) {''')
s=s.replace('    if ((unsigned)site.kind >= VK_FALLBACK_KIND_COUNT) return;',
'''    if ((unsigned)site.kind >= VK_FALLBACK_KIND_COUNT || !fallback_report_enabled()) return;
    unsigned slot = fallback_site_slot(&site);''')
s=s.replace('''    uint32_t i = 0;
    while (i < fallback_rows_used && !fallback_site_equal(fallback_rows[i].site, site)) ++i;
    if (i < fallback_rows_used) ++fallback_rows[i].count;
    else if (i < VK_FALLBACK_ROWS) {
        fallback_rows[i] = (VkFallbackRow){site, scene, ordinal, 1};
        ++fallback_rows_used;
    } else ++fallback_overflow[site.kind];''',
'''    while (fallback_index[slot] && !fallback_site_equal(fallback_rows[fallback_index[slot]-1].site, site))
        slot = (slot + 1) & (VK_FALLBACK_INDEX - 1);
    if (fallback_index[slot]) ++fallback_rows[fallback_index[slot]-1].count;
    else if (fallback_rows_used < VK_FALLBACK_ROWS) {
        fallback_rows[fallback_rows_used] = (VkFallbackRow){site, scene, ordinal, 1};
        fallback_index[slot] = (uint8_t)++fallback_rows_used;
    } else ++fallback_overflow[site.kind];''')
s=s.replace('static void fallback_report_save(uint64_t frame, int final) {',
'''static int fallback_report_enabled(void) {
    int mode = __atomic_load_n(&fallback_report_mode, __ATOMIC_ACQUIRE);
    if (!mode) {
        char path[PLAT_PATH_MAX * 3];
        mode = fallback_report_path(path, sizeof path) ? 2 : 1;
        __atomic_store_n(&fallback_report_mode, mode, __ATOMIC_RELEASE);
    }
    return mode == 2;
}

static void fallback_report_save(uint64_t frame, int final) {''')
s=s.replace('sizeof text - used >= 300','sizeof text - used >= 400')
s=s.replace('''            used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu program=%llu op=%u "
                "set=%u binding=%u cell=%u format=%u extent=%ux%ux%u reason=%u first_scene=%llu first_ordinal=%llu\\\\n",'''.replace('\\\\n','\\n'),
'''            char shader[65] = {0};
            if (s->shader_status == VK_FALLBACK_SHADER_DECLARED)
                for (unsigned j=0; j<sizeof s->shader_key; ++j)
                    snprintf(shader + 2*j, 3, "%02x", s->shader_key[j]);
            static const char *const states[] = {"no-reflected-stage", "declared", "stage-pending", "stage-unavailable", "key-unavailable"};
            used += (size_t)snprintf(text + used, sizeof text - used, "%s count=%llu program=%llu op=%u "
                "set=%u binding=%u cell=%u format=%u extent=%ux%ux%u reason=%u first_scene=%llu first_ordinal=%llu "
                "shader_stage=%u shader=%s shader_status=%s\\\\n",'''.replace('\\\\n','\\n'))
assert 'char shader[65]' in s
s=s.replace('                (unsigned long long)r->scene, (unsigned long long)r->ordinal);',
'''                (unsigned long long)r->scene, (unsigned long long)r->ordinal, s->shader_stage,
                shader[0] ? shader : "-", states[s->shader_status]);''')
s=s.replace('static void fallback_report_frame(uint64_t frame) {\n    if (!fallback_report_started)',
'''static void fallback_report_frame(uint64_t frame) {
    if (!fallback_report_enabled()) return;
    if (!fallback_report_started)''')
p.write_text(s)
