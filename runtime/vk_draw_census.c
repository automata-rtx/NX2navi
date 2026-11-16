// The hot path counts cached shader pointers. Analysis runs once per source shader; summaries use stable input IDs
// so a later run can select the same family. Static candidates still need the runtime's snapshot and range checks.
#include "vk_draw_census.h"
#include "vk_draw_record.h"
#include "cfg.h"
#include "nvn_api.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CENSUS_BUCKETS 4096u
#define CENSUS_TOP 16
enum {
    REJECT_SLOT = 1u << 16, REJECT_ARRAY = 1u << 17, REJECT_SET = 1u << 18,
    REJECT_MISSING = 1u << 19, REJECT_MODULE = 1u << 20
};

typedef struct CensusGroup {
    struct CensusGroup *next, *all_next;
    uint8_t iid[32];
    int stage;
    uint32_t variants, analyzed, bank_min, bank_max, load_min, load_max, rejects;
    uint64_t draws, mesh_draws, candidate_draws, bank_uses, load_uses;
    char error[128];
} CensusGroup;
typedef struct CensusShader {
    struct CensusShader *next;
    const GfxShader *shader;
    CensusGroup *group;
    uint32_t banks, loads;
    int analyzed;
} CensusShader;

static CensusShader *shader_buckets[CENSUS_BUCKETS];
static CensusGroup *group_buckets[CENSUS_BUCKETS], *groups;
static uint64_t first_frame, report_frame, draws, mesh_draws, lost_stage_draws;
static uint32_t n_shaders, n_groups;
static int started, no_alloc;

// Full diagnostics are confined to census mode. Reference, check and optimized runs keep their original report
// cadence and top list so a short-route census does not add large log traffic to the performance comparison.
static int detailed_census(void) {
    static int on = -1;
    if (on < 0) {
        const char *v = cfg_get("NX2NAVI_DRAW_RECORD");
        on = v && !strcmp(v, "census");
    }
    return on;
}

static uint32_t group_hash(const uint8_t iid[32], int stage) {
    uint32_t h = 2166136261u ^ (uint32_t)stage;
    for (int i = 0; i < 32; i++) h = (h ^ iid[i]) * 16777619u;
    return h & (CENSUS_BUCKETS - 1);
}

static void analyze(CensusShader *p) {
    p->analyzed = 1;
    CensusGroup *g = p->group;
    VkDrawRecordAnalysis a;
    uint64_t words;
    char error[128] = {0};
    const uint32_t *spirv = gfx_shader_spirv(p->shader, &words);
    uint32_t rejects = 0;
    if (!vk_draw_record_analyze(spirv, words, &a, error, sizeof error)) {
        rejects |= REJECT_MODULE;
        if (!g->error[0]) snprintf(g->error, sizeof g->error, "%s", error[0] ? error : "analysis failed");
    } else {
        const GfxShaderRes *res;
        int count = gfx_shader_resources(p->shader, GFX_RES_UBO, &res);
        for (int i = 0; i < count; i++) {
            const GfxShaderRes *r = &res[i];
            if (r->slot < 3 || r->slot > 20) { rejects |= REJECT_SLOT; continue; }
            if (r->set != 0) { rejects |= REJECT_SET; continue; }
            if (r->count > 1) { rejects |= REJECT_ARRAY; continue; }
            const VkDrawRecordBinding *b = NULL;
            for (uint32_t j = 0; j < a.n_bindings; j++)
                if (a.bindings[j].set == r->set && a.bindings[j].binding == r->binding) { b = &a.bindings[j]; break; }
            if (!b) { rejects |= REJECT_MISSING; continue; }
            if (b->reason != VK_DR_OK || !b->load_count) {
                uint32_t reason = b->reason < VK_DR_REASON_COUNT ? b->reason : VK_DR_LAYOUT;
                if (reason == VK_DR_OK) reason = VK_DR_NO_LOAD;
                rejects |= 1u << reason;
                continue;
            }
            p->banks++;
            p->loads += b->load_count;
        }
    }
    if (!g->analyzed || p->banks < g->bank_min) g->bank_min = p->banks;
    if (!g->analyzed || p->loads < g->load_min) g->load_min = p->loads;
    if (p->banks > g->bank_max) g->bank_max = p->banks;
    if (p->loads > g->load_max) g->load_max = p->loads;
    g->rejects |= rejects;
    g->analyzed++;
}

static CensusShader *shader_get(const GfxShader *s) {
    uint32_t at = (uint32_t)(((uintptr_t)s >> 4) * 0x9e3779b97f4a7c15ull >> 52);
    for (CensusShader *p = shader_buckets[at]; p; p = p->next) if (p->shader == s) return p;
    if (no_alloc) return NULL;
    CensusShader *p = calloc(1, sizeof *p);
    if (!p) goto failed;
    const uint8_t *iid = gfx_shader_input_id(s);
    int stage = gfx_shader_stage(s);
    uint32_t gi = group_hash(iid, stage);
    CensusGroup *g = group_buckets[gi];
    while (g && (g->stage != stage || memcmp(g->iid, iid, sizeof g->iid))) g = g->next;
    if (!g) {
        g = calloc(1, sizeof *g);
        if (!g) { free(p); goto failed; }
        memcpy(g->iid, iid, sizeof g->iid);
        g->stage = stage;
        g->next = group_buckets[gi], group_buckets[gi] = g;
        g->all_next = groups, groups = g;
        n_groups++;
    }
    p->shader = s, p->group = g;
    p->next = shader_buckets[at], shader_buckets[at] = p;
    g->variants++;
    n_shaders++;
    return p;
failed:
    no_alloc = 1;
    rt_log("vk: draw census: allocation failed; existing entries still counted, new shader draws omitted");
    return NULL;
}

static void note_shader(const GfxShader *s, int mesh) {
    if (!s) return;
    CensusShader *p = shader_get(s);
    if (!p) { lost_stage_draws++; return; }
    CensusGroup *g = p->group;
    if (mesh) { g->mesh_draws++; return; }
    if (!p->analyzed) analyze(p);
    g->draws++;
    g->candidate_draws += p->banks != 0;
    g->bank_uses += p->banks;
    g->load_uses += p->loads;
}

static int more_frequent(const CensusGroup *a, const CensusGroup *b) {
    if (!b || a->draws != b->draws) return !b || a->draws > b->draws;
    int c = memcmp(a->iid, b->iid, sizeof a->iid);
    return c < 0 || (!c && a->stage < b->stage);
}

static int compare_groups(const void *ap, const void *bp) {
    const CensusGroup *a = *(CensusGroup *const *)ap, *b = *(CensusGroup *const *)bp;
    return more_frequent(a, b) ? -1 : more_frequent(b, a) ? 1 : 0;
}

static void reason_append(char *out, size_t cap, const char *s) {
    size_t n = strlen(out);
    if (n < cap) snprintf(out + n, cap - n, "%s%s", n ? "; " : "", s);
}

static void report(uint64_t frame) {
    CensusGroup *top[CENSUS_TOP] = {0};
    CensusGroup **all = detailed_census() && n_groups ? malloc((size_t)n_groups * sizeof *all) : NULL;
    uint32_t n_all = 0;
    uint64_t stage_draws = 0, candidates = 0, bank_uses = 0, load_uses = 0;
    uint32_t mesh_groups = 0;
    for (CensusGroup *g = groups; g; g = g->all_next) {
        stage_draws += g->draws, candidates += g->candidate_draws;
        bank_uses += g->bank_uses, load_uses += g->load_uses;
        mesh_groups += g->mesh_draws != 0;
        if (all) {
            if (g->draws || g->mesh_draws) all[n_all++] = g;
            continue;
        }
        if (!g->draws) continue;
        for (int i = 0; i < CENSUS_TOP; i++) if (more_frequent(g, top[i])) {
            for (int j = CENSUS_TOP - 1; j > i; j--) top[j] = top[j - 1];
            top[i] = g;
            break;
        }
    }
    uint32_t n_report = 0;
    CensusGroup **shown = all ? all : top;
    if (all) qsort(all, n_all, sizeof *all, compare_groups), n_report = n_all;
    else while (n_report < CENSUS_TOP && top[n_report]) n_report++;
    uint64_t shown_draws = 0, shown_candidates = 0, shown_banks = 0, shown_loads = 0;
    for (uint32_t i = 0; i < n_report; i++) {
        const CensusGroup *g = shown[i];
        shown_draws += g->draws, shown_candidates += g->candidate_draws;
        shown_banks += g->bank_uses, shown_loads += g->load_uses;
    }
    rt_log("vk: draw census: cumulative frames %llu..%llu, ordinary_draws=%llu mesh_draws=%llu "
           "unique_input_stages=%u shader_pointers=%u mesh_input_stages=%u ordinary_stage_draws=%llu "
           "candidate_stage_draws=%llu candidate_bank_uses=%llu candidate_static_load_uses=%llu omitted_stage_draws=%llu "
           "reported_families=%u report_scope=%s unreported_stage_draws=%llu unreported_candidate_stage_draws=%llu "
           "unreported_candidate_bank_uses=%llu unreported_candidate_static_load_uses=%llu",
           (unsigned long long)first_frame, (unsigned long long)frame, (unsigned long long)draws,
           (unsigned long long)mesh_draws, n_groups, n_shaders, mesh_groups, (unsigned long long)stage_draws,
           (unsigned long long)candidates, (unsigned long long)bank_uses, (unsigned long long)load_uses,
           (unsigned long long)lost_stage_draws, n_report, all ? "all" : "top16",
           (unsigned long long)(stage_draws - shown_draws), (unsigned long long)(candidates - shown_candidates),
           (unsigned long long)(bank_uses - shown_banks), (unsigned long long)(load_uses - shown_loads));
    static const char *const stages[] = {"VS", "TCS", "TES", "GS", "FS", "CS", "TS", "MS"};
    static const char hex[] = "0123456789abcdef";
    for (uint32_t i = 0; i < n_report; i++) {
        CensusGroup *g = shown[i];
        char iid[65], reasons[512] = {0};
        for (int k = 0; k < 32; k++) iid[2*k] = hex[g->iid[k] >> 4], iid[2*k+1] = hex[g->iid[k] & 15];
        iid[64] = 0;
        for (uint32_t k = 1; k < VK_DR_REASON_COUNT; k++)
            if (g->rejects & (1u << k)) reason_append(reasons, sizeof reasons, vk_draw_record_reason(k));
        if (g->rejects & REJECT_SLOT) reason_append(reasons, sizeof reasons, "other UBO slots retained");
        if (g->rejects & REJECT_SET) reason_append(reasons, sizeof reasons, "other descriptor sets retained");
        if (g->rejects & REJECT_ARRAY) reason_append(reasons, sizeof reasons, "descriptor array");
        if (g->rejects & REJECT_MISSING) reason_append(reasons, sizeof reasons, "reflection binding absent in analysis");
        if (g->rejects & REJECT_MODULE) reason_append(reasons, sizeof reasons, g->error);
        const char *stage = g->stage >= 0 && g->stage < (int)(sizeof stages / sizeof *stages) ? stages[g->stage] : "?";
        rt_log("vk: draw census top=%u iid=%s stage=%s draws=%llu mesh_draws=%llu variants=%u "
               "candidate_banks=%u..%u candidate_static_loads=%u..%u candidate_stage_draws=%llu "
               "candidate_bank_uses=%llu candidate_static_load_uses=%llu rejected_or_retained=%s",
               i + 1, iid, stage, (unsigned long long)g->draws, (unsigned long long)g->mesh_draws, g->variants,
               g->bank_min, g->bank_max, g->load_min, g->load_max, (unsigned long long)g->candidate_draws,
               (unsigned long long)g->bank_uses, (unsigned long long)g->load_uses,
               reasons[0] ? reasons : "none");
    }
    free(all);
}

void vk_draw_census_note(const GfxShader *vs, const GfxShader *fs, int mesh) {
    uint64_t frame = __atomic_load_n(&gfx_counters.frames, __ATOMIC_RELAXED);
    if (!started) first_frame = report_frame = frame, started = 1;
    if (frame - report_frame >= (detailed_census() ? 60u : 600u)) report(frame), report_frame = frame;
    if (mesh) mesh_draws++; else draws++;
    note_shader(vs, mesh);
    note_shader(fs, mesh);
}
