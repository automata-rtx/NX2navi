
#include <stdint.h>
#include <stddef.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef struct { int id, refs; } dpool_t;
typedef struct { uint64_t serial; int refs; } tex_t;
typedef struct VkExec {
 struct { const tex_t *color[8], *depth; } rt;
 const dpool_t *samp_pool, *tex_pool;
 uint64_t ubo, vertex, pushed;
 uint8_t views;
 uint32_t rt_resolved, dirty;
 uint64_t tex_serial;
} VkExec;
typedef struct { unsigned op, size, value; } op_hdr;
enum { OP_END, OP_WAIT, OP_DRAW, OP_BIND, VK_EXEC_DIRTY_ALL=0xff, RB_HELD=1 };
static uint64_t vk_exec_submit_seq=10;
static unsigned vk_exec_brk, vk_exec_signalled;
#define RP_SCOPE(...)
#define RP_VALUE(...)
static struct {int on;} RR;
static void runs_break(int why) { assert(why==RB_HELD); }
static void vk_exec_pass_end(VkExec *x) { assert(x); }
static void vk_exec_barrier(VkExec *x) { assert(x); }
static void vk_exec_evt(char code, const void *x, int v) { (void)code;(void)x;(void)v; }
static void vk_exec_draw_state_adopted(VkExec *x) { assert(x); }
static void vk_exec_draw_new_cb(void) {}
static void rt_log(const char *f, ...) { (void)f; }
static void rt_fatal(const char *f, ...) { fputs(f,stderr); abort(); }
typedef struct { uint64_t handle; int refs; } Lease;
static Lease old_lease, follower_lease;
static op_hdr raw[2][5];
static tex_t old_target={7,0}, replacement={7,0}, different={19,0};
static dpool_t old_sampler={1,0}, old_table={2,0}, live_sampler={1,0}, live_table={2,0};
static int copied_pool_refs, draw_count, waits;
static int events[8];
static const op_hdr *nvn_op_first(uint64_t h) { return (void *)(uintptr_t)h; }
static const op_hdr *nvn_op_next(const op_hdr *h) { return (void *)((const uint8_t *)h+h->size); }
static const void *nvn_op_payload(const op_hdr *h) { return &h->value; }
static int vk_exec_event_met(const void *p) { return events[*(const unsigned *)p]; }
static void *nvn_record_retain_pins(uint64_t handle) {
 Lease *l = handle == old_lease.handle ? &old_lease : handle == follower_lease.handle ? &follower_lease : NULL;
 if (l) l->refs++;
 return l;
}
static void nvn_record_release_pins(void *ptr) { assert(((Lease *)ptr)->refs > 0); ((Lease *)ptr)->refs--; }
static void nvn_descriptor_pool_publication_stream(const op_hdr *h, void *ignored, int delta) {
 (void)ignored; assert(h->op==OP_BIND); copied_pool_refs+=delta;
}
static const tex_t *nvn_texture_retain_exact_pin(const tex_t *t) {
 if (t) ((tex_t *)t)->refs++;
 return t;
}
static void nvn_texture_release_exact_pin(const tex_t *t) {
 if (t) { assert(t->refs>0); ((tex_t *)t)->refs--; }
}
static void nvn_sampler_publication_ref(const dpool_t *s,int d) {
 if (s) { ((dpool_t *)s)->refs+=d; assert(s->refs>=0); }
}
static void nvn_texture_pool_publication_ref(const dpool_t *s,int d) { nvn_sampler_publication_ref(s,d); }

#define CONT_MAX 36
#define EVO_QUEUES 16
typedef struct Cont {
    struct Cont *next;      // the next submission of the same queue
    uint64_t *h;            // private copies of the recordings it has still to walk (cont_new), the one being walked
    int n, i;
    const op_hdr *at;       // the wait it stopped at in h[i] (NULL: not started)
    uint64_t since;         // vk_exec_submit_seq when it stopped
    void **pin_leases;
    const tex_t *target_pins[9];
    int has_st;             // st holds the queue's state (else the running state carries over, as for any submission)
    uint8_t *st;
} Cont;
static struct { uintptr_t q; Cont *head, *tail; } evq[EVO_QUEUES];
static int evo_on = -1, evo_in;     // knob; inside a continuation
static uintptr_t evo_queue;         // queue of the stream being walked (0: it cannot stop at a wait)
static int evo_pending;             // continuations held
static uint64_t evo_held, evo_resumed, evo_forced, evo_switches;   // since the last perf line
int vk_exec_held(void) { return evo_pending; }
#define ST_LO offsetof(VkExec, rt)
#define ST_HI offsetof(VkExec, views)

static const op_hdr *walk(VkExec *ex, const op_hdr *h, int depth, uint64_t owner);


static Cont *cont_new(const uint64_t *h, int n, int from, const op_hdr *at) {
    Cont *c = calloc(1, sizeof *c);
    if (!c || !(c->h = calloc((size_t)(n - from) + 1, sizeof *c->h)) ||
        !(c->pin_leases = calloc((size_t)(n - from), sizeof *c->pin_leases)))
        rt_fatal("vk: out of memory (held submission)");
    for (int k = from; k < n; k++) {
        void *lease = nvn_record_retain_pins(h[k]);
        const op_hdr *x = nvn_op_first(h[k]);
        uint64_t bytes = 0;
        for (; x->op != OP_END; x = nvn_op_next(x)) bytes += x->size;
        bytes += x->size;
        uint8_t *copy = malloc(bytes);
        if (!copy) rt_fatal("vk: out of memory (held submission, %llu bytes)", (unsigned long long)bytes);
        memcpy(copy, (const void *)(uintptr_t)h[k], bytes);
        if (!lease) nvn_descriptor_pool_publication_stream((const op_hdr *)copy, NULL, 1);
        c->pin_leases[k - from] = lease;
        c->h[k - from] = (uintptr_t)copy;
        if (k == from && at) c->at = (const op_hdr *)(const void *)(copy + ((const uint8_t *)at - (const uint8_t *)(uintptr_t)h[k]));
    }
    c->n = n - from;
    c->since = vk_exec_submit_seq;
    return c;
}

static void continuation_pool_refs(const uint8_t *state, int delta) {
    const dpool_t *token;
    memcpy(&token, state + offsetof(VkExec, samp_pool) - ST_LO, sizeof token);
    nvn_sampler_publication_ref(token, delta);
    memcpy(&token, state + offsetof(VkExec, tex_pool) - ST_LO, sizeof token);
    nvn_texture_pool_publication_ref(token, delta);
}

static void exec_pool_refs(const VkExec *ex, int delta) {
    nvn_sampler_publication_ref(ex->samp_pool, delta);
    nvn_texture_pool_publication_ref(ex->tex_pool, delta);
}

static void cont_drop_target_pins(Cont *c) {
    for (unsigned i = 0; i < 9; ++i) {
        nvn_texture_release_exact_pin(c->target_pins[i]);
        c->target_pins[i] = NULL;
    }
}

static void cont_save_state(Cont *c, const VkExec *ex) {
    if (!c->st && !(c->st = malloc(ST_HI - ST_LO))) rt_fatal("vk: out of memory (queue state)");
    if (c->has_st) continuation_pool_refs(c->st, -1);
    cont_drop_target_pins(c);
    memcpy(c->st, (const uint8_t *)ex + ST_LO, ST_HI - ST_LO);
    for (unsigned i = 0; i < 8; ++i) c->target_pins[i] = nvn_texture_retain_exact_pin(ex->rt.color[i]);
    c->target_pins[8] = nvn_texture_retain_exact_pin(ex->rt.depth);
    exec_pool_refs(ex, 1);
    c->has_st = 1;
}

static void cont_free(Cont *c) {
    cont_drop_target_pins(c);
    if (c->has_st) continuation_pool_refs(c->st, -1);
    for (int k = 0; k < c->n; k++) {
        if (c->pin_leases[k]) nvn_record_release_pins(c->pin_leases[k]);
        else nvn_descriptor_pool_publication_stream((const op_hdr *)(uintptr_t)c->h[k], NULL, -1);
        free((void *)(uintptr_t)c->h[k]);
    }
    free(c->pin_leases);
    free(c->h), free(c->st), free(c);
}

void vk_exec_continuations_cancel(void) {
    for (unsigned i = 0; i < EVO_QUEUES; ++i) {
        while (evq[i].head) {
            Cont *c = evq[i].head;
            evq[i].head = c->next;
            cont_free(c);
        }
        evq[i].tail = NULL;
    }
    evo_pending = 0;
}

static void cont_push(int slot, Cont *c) {
    if (evq[slot].tail) evq[slot].tail->next = c;
    else evq[slot].head = c;
    evq[slot].tail = c;
    evo_pending++;
}

// Swaps the queue state in ex with buf (ST_HI - ST_LO bytes); what the swapped-in state names is bound again.
static void st_swap(VkExec *ex, uint8_t *buf) {
    static uint8_t tmp[ST_HI - ST_LO];
    memcpy(tmp, (uint8_t *)ex + ST_LO, sizeof tmp);
    memcpy((uint8_t *)ex + ST_LO, buf, sizeof tmp);
    memcpy(buf, tmp, sizeof tmp);
    vk_exec_draw_state_adopted(ex);
    ex->rt_resolved = 0;
    ex->dirty = VK_EXEC_DIRTY_ALL;
    ex->tex_serial++;
    vk_exec_draw_new_cb();
}

static int cont_ready(const Cont *c) {
    return !c->at || vk_exec_event_met(nvn_op_payload(c->at)) || vk_exec_submit_seq - c->since > CONT_MAX;
}


static int cont_walk(VkExec *ex, Cont *c) {
    RP_SCOPE(rp_cont_walk, RP_CONT_WALK);
    RP_VALUE(RPK_CONT_SINCE, c->since);
    RP_VALUE(RPK_CONT_INDEX, c->i);
    RP_VALUE(RPK_HANDLES, c->n);
    if (c->at && !vk_exec_event_met(nvn_op_payload(c->at))) {
        evo_forced++;
        vk_exec_evt('F', NULL, 0);
        static int logged;
        if (logged++ < 8)
            rt_log("vk: event order: a held submission goes on after %llu submissions without its signal",
                   (unsigned long long)(vk_exec_submit_seq - c->since));
    }
    for (; c->i < c->n; c->i++) {
        const op_hdr *from = c->at ? nvn_op_next(c->at) : nvn_op_first(c->h[c->i]);
        c->at = NULL;
        const op_hdr *stop = walk(ex, from, 0, c->h[c->i]);
        if (stop) {
            c->at = stop;
            c->since = vk_exec_submit_seq;
            return 1;
        }
    }
    return 0;
}

// Runs the held continuations whose wait holds now, in the command buffer being recorded, until none can go on.
static void evo_resume(VkExec *ex) {
    if (evo_in || !evo_pending) return;
    RP_SCOPE(rp_resume, RP_CONT_RESUME);
    RP_VALUE(RPK_HELD_BEFORE, evo_pending);
    vk_exec_signalled = 0;
    uintptr_t run_q = evo_queue;
    for (int progress = 1; progress;) {
        progress = 0;
        for (int s = 0; s < EVO_QUEUES; s++) {
            Cont *c = evq[s].head;
            if (!c || !cont_ready(c)) continue;
            progress = 1;
            evo_switches++;
            vk_exec_brk++;
            if (RR.on > 0) runs_break(RB_HELD);
            vk_exec_pass_end(ex);
            vk_exec_barrier(ex);
            uint8_t *mine = malloc(ST_HI - ST_LO);
            if (!mine) rt_fatal("vk: out of memory (queue state)");
            memcpy(mine, (uint8_t *)ex + ST_LO, ST_HI - ST_LO);
            exec_pool_refs(ex, 1);
            if (c->has_st) {
                st_swap(ex, c->st);
                // The installed targets remain the active state until another capture or submission entry.
                cont_drop_target_pins(c);
            }
            evo_in = 1, evo_queue = evq[s].q;
            for (;;) {
                evo_resumed++;
                vk_exec_evt('r', (const void *)evq[s].q, 0);
                if (cont_walk(ex, c)) {   // waits again: the queue's state stays with it
                    vk_exec_evt('w', NULL, 0);
                    vk_exec_pass_end(ex);
                    cont_save_state(c, ex);
                    break;
                }
                evq[s].head = c->next;   // done: the queue's next submission starts with the state this one left
                if (!evq[s].head) evq[s].tail = NULL;
                evo_pending--;
                vk_exec_evt('d', NULL, 0);
                cont_free(c);
                c = evq[s].head;
                if (!c) break;
                if (c->has_st) continuation_pool_refs(c->st, -1);
                cont_drop_target_pins(c);
                c->has_st = 0;
            }
            evo_in = 0, evo_queue = run_q;
            vk_exec_pass_end(ex);
            vk_exec_barrier(ex);
            exec_pool_refs(ex, -1);
            memcpy((uint8_t *)ex + ST_LO, mine, ST_HI - ST_LO);   // the running stream's state back
            vk_exec_draw_state_adopted(ex);
            ex->rt_resolved = 0;
            ex->dirty = VK_EXEC_DIRTY_ALL;
            ex->tex_serial++;
            vk_exec_draw_new_cb();
            free(mine);
        }
    }
}



static const op_hdr *walk(VkExec *x,const op_hdr *h,int depth,uint64_t owner) {
 assert(!depth && owner && old_lease.refs==1);
 for (;h->op!=OP_END;h=nvn_op_next(h)) {
  if (h->op==OP_WAIT) {
   if (!events[h->value]) { waits++; return h; }
  } else if (h->op==OP_DRAW) {
   assert(x->rt.color[0]==&old_target && x->rt.depth==&different && x->ubo==UINT64_C(0x115));
   assert(x->samp_pool==&old_sampler && x->tex_pool==&old_table && x->pushed==UINT64_C(0x55));
   assert(old_sampler.refs>0 && old_table.refs>0 && old_lease.refs==1);
   if (!draw_count++) assert(h->value==71 && x->vertex==16);
   else assert(h->value==72 && x->vertex==32);
   x->vertex=32;
  } else assert(0);
 }
 return NULL;
}
static VkExec authored(void) {
 return (VkExec){.rt={{&old_target},&different},.samp_pool=&old_sampler,.tex_pool=&old_table,
                 .ubo=UINT64_C(0x115),.pushed=UINT64_C(0x55),.vertex=16};
}
int main(void) {
 raw[0][0]=(op_hdr){OP_WAIT,sizeof(op_hdr),1};
 raw[0][1]=(op_hdr){OP_DRAW,sizeof(op_hdr),71};
 raw[0][2]=(op_hdr){OP_WAIT,sizeof(op_hdr),2};
 raw[0][3]=(op_hdr){OP_DRAW,sizeof(op_hdr),72};
 raw[0][4]=(op_hdr){OP_END,sizeof(op_hdr),0};
 raw[1][0]=(op_hdr){OP_BIND,sizeof(op_hdr),0};
 raw[1][1]=(op_hdr){OP_END,sizeof(op_hdr),0};
 old_lease=(Lease){(uintptr_t)&raw[0],0};
 uint64_t handles[2]={old_lease.handle,(uintptr_t)&raw[1]};
 VkExec curr=authored();
 old_sampler.refs=old_table.refs=1;
 Cont *c=cont_new(handles,1,0,&raw[0][0]);
 assert(c->at==nvn_op_first(c->h[0]) && old_lease.refs==1);
 cont_save_state(c,&curr); cont_push(0,c);
 evo_held++;
 assert(old_sampler.refs==2 && old_table.refs==2 && old_target.refs==1 && different.refs==1);
 const tex_t *native=(const tex_t *)c->target_pins[0];
 assert(native==&old_target && native!=&replacement && replacement.serial==native->serial);
 exec_pool_refs(&curr,-1);
 curr=(VkExec){.rt={{&replacement},NULL},.samp_pool=&live_sampler,.tex_pool=&live_table,.ubo=7,.vertex=33,.pushed=9};
 exec_pool_refs(&curr,1);
 raw[0][1].value=999; raw[0][3].value=999;
 events[1]=1; vk_exec_submit_seq++;
 evo_resume(&curr);
 assert(draw_count==1 && waits==1 && evo_pending==1 && old_lease.refs==1);
 assert(old_target.refs==1 && different.refs==1 && old_sampler.refs==1 && old_table.refs==1);
 assert(curr.rt.color[0]==&replacement && curr.ubo==7 && curr.pushed==9 && curr.vertex==33);
 events[2]=1; vk_exec_submit_seq++;
 evo_resume(&curr);
 assert(draw_count==2 && !evo_pending && !old_lease.refs && !old_target.refs && !different.refs);
 assert(!old_sampler.refs && !old_table.refs && live_sampler.refs==1 && live_table.refs==1);
 raw[0][1].value=71; raw[0][3].value=72;
 c=cont_new(handles,2,0,&raw[0][0]);
 VkExec pending=authored(); cont_save_state(c,&pending); cont_push(0,c);
 assert(old_lease.refs==1 && copied_pool_refs==1 && vk_exec_held()==1);
 vk_exec_continuations_cancel();
 assert(draw_count==2 && !old_lease.refs && !copied_pool_refs && !vk_exec_held() && !old_target.refs && !old_sampler.refs && !old_table.refs);
 assert(curr.rt.color[0]==&replacement && curr.samp_pool==&live_sampler && curr.tex_pool==&live_table);
 assert(evo_held==1 && evo_on==-1 && vk_exec_brk==2 && evo_switches==2 && evo_resumed==2 && !evo_forced && !vk_exec_signalled);
 puts("event resume preserves copied commands, exact target and named bindings across a second wait; no retained pin after cancellation");
}
