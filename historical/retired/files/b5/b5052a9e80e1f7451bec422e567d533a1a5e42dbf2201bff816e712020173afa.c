
#include <stdint.h>
#include <stdlib.h>
#include <stddef.h>
#include <assert.h>
#include <string.h>
#include <stdio.h>
typedef struct { uint32_t op,size; } op_hdr;
typedef unsigned dpool_t;
typedef struct { const dpool_t *pool; } p_set_pool;
typedef struct { uint64_t target; } p_jump;
typedef struct { uint64_t bits; } p_set_rt;
typedef struct { p_set_rt rt; } VkExec;
typedef struct { uint64_t begin,end; uint32_t ops,draws,kind,draw_stride; } NvnRecordSpan;
typedef struct { const uint8_t *commands; size_t bytes; const NvnRecordSpan *spans; size_t nspans; } NvnRecordPlan;
typedef struct { NvnRecordSpan *v; size_t n, cap; } span_list;
enum { OP_BEGIN, OP_DRAW, OP_DRAW_IDX, OP_DRAW_IDX_IND, OP_DRAW_MESH, OP_DRAW_MESH_IND, OP_SET_RT, OP_SET_TEX_POOL,
       OP_JUMP, OP_UPDATE_UB, OP_CLEAR_COLOR, OP_CLEAR_DS, OP_END, OP_COUNT_ };
enum { NVN_PLAN_SERIAL, NVN_PLAN_RUN, NVN_PLAN_TARGET, NVN_PLAN_CLEAR, NVN_PLAN_MESH, NVN_PLAN_UPDATE };
enum { GE_RUN, GE_TARGET, GE_UB, GE_MESH, GE_LIMIT };
#define GROUP_PEEK 65536u
static struct {int mesh_fallback;} context;
static typeof(context) *vk_ctx(void) { return &context; }
static int vk_gpu_passes_capturing(void) { return 0; }
static uint32_t nvn_record_op_class(uint32_t op) {
 switch(op) {
 case OP_END:return NVN_PLAN_SERIAL;
 case OP_SET_RT:return NVN_PLAN_TARGET;
 case OP_CLEAR_COLOR:case OP_CLEAR_DS:return NVN_PLAN_CLEAR;
 case OP_DRAW_MESH:case OP_DRAW_MESH_IND:return NVN_PLAN_MESH;
 case OP_UPDATE_UB:return NVN_PLAN_UPDATE;
 default:return NVN_PLAN_RUN;
 }
}
static int run_op(uint32_t op) { return nvn_record_op_class(op)!=NVN_PLAN_SERIAL; }
static int nvn_texture_pool_publication_token(const dpool_t *token) { return (uintptr_t)token & 1; }
static const void *nvn_op_payload(const op_hdr *h) { return h + 1; }
static const op_hdr *nvn_op_next(const op_hdr *h) { return (const void *)((const uint8_t *)h+h->size); }
static void rt_fatal(const char *s) { fputs(s,stderr); abort(); }
static void *realloc_wait(void *ptr,size_t bytes,const char *name) { (void)name; return realloc(ptr,bytes); }

static inline int nvn_texture_pool_command_ordered(uint32_t opcode, const void *payload) {
    return opcode == OP_SET_TEX_POOL && nvn_texture_pool_publication_token(((const p_set_pool *)payload)->pool);
}
static void span_finish_draw(span_list *s) {
    if (!s->n) return;
    NvnRecordSpan *last = &s->v[s->n - 1];
    if (!last->draw_stride || last->ops >= 4) return;
    last->draw_stride = 0;
    if (s->n > 1) {
        NvnRecordSpan *prev = last - 1;
        if (prev->kind == NVN_PLAN_RUN && !prev->draw_stride && prev->ops <= 1024 - last->ops) {
            prev->end = last->end, prev->ops += last->ops, prev->draws += last->draws;
            s->n--;
        }
    }
}
static uint32_t replay_span_class(uint32_t opcode, const void *payload) {
    return nvn_texture_pool_command_ordered(opcode, payload) ? NVN_PLAN_SERIAL : nvn_record_op_class(opcode);
}
static void span_add(span_list *s, const op_hdr *h, const void *payload, size_t at) {
    const uint32_t kind = replay_span_class(h->op, payload);
    uint32_t draw = h->op == OP_DRAW || h->op == OP_DRAW_IDX || h->op == OP_DRAW_IDX_IND || kind == NVN_PLAN_MESH;
    uint32_t stride = draw && kind == NVN_PLAN_RUN ? h->size : 0;
    if (s->n && s->v[s->n - 1].draw_stride != stride) span_finish_draw(s);
    NvnRecordSpan *last = s->n ? &s->v[s->n - 1] : NULL;
    // Bounded ordinary spans keep the replay's finite read-ahead limit exact. State-dependent boundaries are
    // single-operation spans, so replay still inspects the target, mesh mode and update order at their original place.
    if (kind == NVN_PLAN_RUN && last && last->kind == kind && last->draw_stride == stride && last->ops < 1024) {
        last->end = at + h->size;
        last->ops++;
        last->draws += draw;
        return;
    }
    if (s->n == s->cap) {
        if (s->cap > SIZE_MAX / 2 / sizeof *s->v) rt_fatal("nvn: replay plan too large");
        size_t cap = s->cap ? 2 * s->cap : 64;
        NvnRecordSpan *v = realloc_wait(s->v, cap * sizeof *v, "command replay plan");
        if (!v) rt_fatal("nvn: command replay plan allocation");
        s->v = v, s->cap = cap;
    }
    s->v[s->n++] = (NvnRecordSpan){at, at + h->size, 1, draw, kind, stride};
}
static uint32_t group_peek(const VkExec *ex, const op_hdr *h, const op_hdr **end, int *why, uint32_t *end_op) {
    uint32_t draws = 0;
    *end_op = 0;
    int begun = 0;
    const p_set_rt *rt = &ex->rt;
    *why = GE_LIMIT;
    // mesh draws stay on the submitting thread with the mesh fallback (its buffers are shared) and while
    // NX2NAVI_GPU_PASSES copies their workgroup counts (one list)
    int mesh_serial = vk_ctx()->mesh_fallback || vk_gpu_passes_capturing();
    for (uint32_t ops = 0; ops < GROUP_PEEK; ops++) {
        if (h->size < sizeof *h || (h->size & 7) || h->op >= OP_COUNT_) { *why = GE_RUN; break; }   // the walk reports it
        const void *a = nvn_op_payload(h);
        if (h->op == OP_JUMP) {
            h = (const op_hdr *)(uintptr_t)((const p_jump *)a)->target;
            continue;
        }
        if (!run_op(h->op) || nvn_texture_pool_command_ordered(h->op, a)) {
            *why = GE_RUN, *end_op = h->op;
            break;
        }
        if (h->op == OP_UPDATE_UB) { *why = GE_UB; break; }
        int mesh = h->op == OP_DRAW_MESH || h->op == OP_DRAW_MESH_IND;
        if (mesh && mesh_serial) { *why = GE_MESH; break; }
        if (h->op == OP_SET_RT && memcmp(rt, a, sizeof *rt)) {
            if (begun) { *why = GE_TARGET; break; }   // another pass: the next group
            rt = a;
        }
        if (h->op == OP_DRAW || h->op == OP_DRAW_IDX || h->op == OP_DRAW_IDX_IND || mesh) draws++, begun = 1;
        if (h->op == OP_CLEAR_COLOR || h->op == OP_CLEAR_DS) begun = 1;
        h = nvn_op_next(h);
    }
    *end = h;
    return draws;
}
static int group_peek_plan(const VkExec *ex, const NvnRecordPlan *plan, const op_hdr *h,
                           const op_hdr **end, int *why, uint32_t *end_op, uint32_t *draws) {
    if (!plan || !plan->nspans) return 0;
    uintptr_t base = (uintptr_t)plan->commands, at = (uintptr_t)h;
    if (at < base || at - base >= plan->bytes) return 0;
    size_t offset = (size_t)(at - base), lo = 0, hi = plan->nspans;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        if (plan->spans[m].begin < offset) lo = m + 1;
        else hi = m;
    }
    if (lo == plan->nspans || plan->spans[lo].begin != offset) return 0;
    uint32_t ops = 0;
    *draws = 0, *end_op = 0, *why = GE_LIMIT;
    int begun = 0, mesh_serial = vk_ctx()->mesh_fallback || vk_gpu_passes_capturing();
    const p_set_rt *rt = &ex->rt;
    for (size_t i = lo; i < plan->nspans; i++) {
        const NvnRecordSpan *s = &plan->spans[i];
        h = (const op_hdr *)(plan->commands + s->begin);
        if (ops == GROUP_PEEK) { *end = h; return 1; }
        if (s->kind == NVN_PLAN_SERIAL) {
            *why = GE_RUN, *end_op = h->op, *end = h;
            return 1;
        }
        if (s->kind == NVN_PLAN_UPDATE) { *why = GE_UB, *end = h; return 1; }
        if (s->kind == NVN_PLAN_MESH && mesh_serial) { *why = GE_MESH, *end = h; return 1; }
        if (s->kind == NVN_PLAN_TARGET) {
            const p_set_rt *next = nvn_op_payload(h);
            if (memcmp(rt, next, sizeof *rt)) {
                if (begun) { *why = GE_TARGET, *end = h; return 1; }
                rt = next;
            }
        }
        if (s->ops > GROUP_PEEK - ops) return 0;
        ops += s->ops;
        *draws += s->draws;
        if (s->draws || s->kind == NVN_PLAN_CLEAR) begun = 1;
    }
    return 0;   // a valid recording has an explicit END boundary; unknown metadata keeps the original path
}

typedef struct { op_hdr h; uintptr_t p; } Cmd;
static void check(const dpool_t *token,unsigned want,const int boundary) {
 const Cmd cmd[]={{ {OP_BEGIN,sizeof(Cmd)},0},{{OP_DRAW,sizeof(Cmd)},0},
      {{OP_SET_TEX_POOL,sizeof(Cmd)},(uintptr_t)token},{{OP_DRAW_IDX,sizeof(Cmd)},0},{{OP_END,sizeof(Cmd)},0}};
 span_list spans={0};
 for (unsigned i=0;i<sizeof cmd/sizeof *cmd;i++) span_add(&spans,&cmd[i].h,&cmd[i].p,sizeof(Cmd)*i);
 NvnRecordPlan plan={(const uint8_t *)cmd,sizeof cmd,spans.v,spans.n};
 const op_hdr *raw_end=NULL, *plan_end=NULL;
 uint32_t rd=0, pd=0, raw_op=0, plan_op=0;
 int raw_reason, plan_reason;
 VkExec ex={0};
 rd=group_peek(&ex,&cmd[0].h,&raw_end,&raw_reason,&raw_op);
 assert(group_peek_plan(&ex,&plan,&cmd[0].h,&plan_end,&plan_reason,&plan_op,&pd));
 assert(raw_end==&cmd[boundary].h && rd==want && rd==pd);
 assert(raw_end==plan_end && raw_reason==GE_RUN && plan_reason==GE_RUN);
 assert(raw_op==cmd[boundary].h.op && plan_op==raw_op);
 free(spans.v);
}
int main(void) {
 check((const dpool_t *)(uintptr_t)32,2,4); // legacy pools can still share the original worker group
 check((const dpool_t *)(uintptr_t)33,1,2); // never cross the original named set
 assert(replay_span_class(OP_SET_TEX_POOL,&(p_set_pool){0})==NVN_PLAN_RUN);
 puts("planned and raw group boundaries agree for original named and legacy pools");
}
