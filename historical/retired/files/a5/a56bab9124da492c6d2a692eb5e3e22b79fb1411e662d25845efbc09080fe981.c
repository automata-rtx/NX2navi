
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
typedef struct VkUsnapRequest VkUsnapRequest;
typedef struct {int id, freed;uint64_t fence;} Arena;
typedef struct {int id, freed;} MotionOwnerSnapshot;
typedef struct {uint64_t lo,hi,offset;int dropped;} Reg;
typedef int PlatMutex;
static PlatMutex free_lock;
static void plat_mutex_lock(PlatMutex *m){assert(!*m); *m=1;}
static void plat_mutex_unlock(PlatMutex *m){ assert(*m); *m=0;}
static void vk_regular_snapshot_release(Arena *a){assert(a&&!a->freed);a->freed=1;}
static void motion_owner_release(MotionOwnerSnapshot *m){if(m){assert(!m->freed);m->freed=1;}}
static void wr_prune(void){}
static int wr_hits(uint64_t lo,uint64_t hi){return lo<=22&&hi>22;}
static struct { Arena *arena; MotionOwnerSnapshot *owners; Reg *reg; int creg,nreg,on; uint64_t fence,refused,subs,regions,bytes,copy_ns,inflight;} U;
static void *grow(void *p,int *cap,size_t elem){*cap+=2;return realloc(p,(size_t)*cap*elem);}
#define RP_SCOPE(a,b) ((void)0)
#define RP_VALUE(a,b) ((void)0)
#define RP_CALL(region,expression) (expression)
static struct {int on;uint64_t since, after, capped;} PH;
#define PH_MAX 30
static volatile uint64_t vk_exec_submit_seq;
static void vk_sync_start(void){}
static void vk_present_drain(void){}
static void vk_exec_gate_wait(const uint64_t *handles,int n){ assert(!n || handles); }
static void vk_texture_new_submit(void){}
static int vk_exec_event_at_sync(void){return 0;}
static int vk_exec_held(void){return 0;}
static int vk_exec_held_ready(void){return 0;}
static void held_resume(void){abort();}
static void ph_flush(uint64_t *why){(void)why;abort();}
static uint64_t submit_sync(const uint64_t *, int);
struct VkUsnapRequest {
    MotionOwnerSnapshot *owners;
    Arena *arena;
    Reg *reg;
    int nreg;
    uint64_t total, refused, ns;
};
static _Thread_local VkUsnapRequest *incoming_request;

VkUsnapRequest *vk_usnap_request_select(VkUsnapRequest *request) {
    VkUsnapRequest *previous = incoming_request;
    incoming_request = request;
    return previous;
}

void vk_usnap_request_release(VkUsnapRequest *t) {
    if (!t) return;
    if (t->arena) vk_regular_snapshot_release(t->arena);
    motion_owner_release(t->owners);
    free(t->reg);
    free(t);
}
static int adopt(void) {
    VkUsnapRequest *t = vk_usnap_request_select(NULL);
    if (!t) return 0;
    U.refused += t->refused;
    if (t->arena) {
        wr_prune();
        while (U.creg < t->nreg) U.reg = grow(U.reg, &U.creg, sizeof *U.reg);
        memcpy(U.reg, t->reg, (size_t)t->nreg * sizeof *U.reg);
        U.nreg = t->nreg;
        for (int i = 0; i < U.nreg; i++)   // a GPU write in flight: the mirror holds those bytes, not guest memory
            if (wr_hits(U.reg[i].lo, U.reg[i].hi)) U.reg[i].dropped = 1, U.inflight++;
        U.arena = t->arena, t->arena = NULL;
        plat_mutex_lock(&free_lock);
        U.arena->fence = U.fence;
        plat_mutex_unlock(&free_lock);
        U.on = 1;
        U.owners = t->owners, t->owners = NULL;
        U.subs++, U.regions += (uint64_t)U.nreg, U.bytes += t->total, U.copy_ns += t->ns;
    }
    vk_usnap_request_release(t);
    return 1;
}

static int accept, encounters;
static Arena *expected;
static uint64_t vk_sync_submit(const uint64_t *handles,int n) {
    assert(handles && n==2 && handles[0]==77); encounters++;
    if (!accept) return 0;
    assert(adopt() == (expected != NULL));
    assert(U.arena==expected); if (expected) assert(U.reg[0].offset==(uint64_t)expected->id);
    return 3;
}
static VkUsnapRequest *capture(Arena *a,MotionOwnerSnapshot *m, uint64_t first) {
    VkUsnapRequest *p=calloc(1,sizeof *p); p->arena=a;p->owners=m;p->nreg=1;
    p->reg=malloc(sizeof *p->reg); p->reg[0]=(Reg){first,first+3,(uint64_t)a->id,0}; return p;
}
static uint64_t submit_sync_capture(const uint64_t *handles, int n, VkUsnapRequest *snapshot) {
    RP_SCOPE(rp_request, RP_REQUEST);
    RP_VALUE(RPK_HANDLES, n);
    vk_sync_start();
    if (PH.on && n) {   // a present waits: what can go on goes first, then the present, then this submission
        held_resume();
        if (!vk_exec_held()) ph_flush(&PH.after);
    }
    RP_CALL(RP_PRESENT_DRAIN, vk_present_drain());
    RP_CALL(RP_GATE_WAIT, vk_exec_gate_wait(handles, n));   // a submission that begins with a wait for the CPU's signal: before its copies
    RP_CALL(RP_TEXTURE_SUBMIT, vk_texture_new_submit());
    VkUsnapRequest *previous = vk_usnap_request_select(snapshot);
    uint64_t f = vk_sync_submit(handles, n);
    vk_usnap_request_release(vk_usnap_request_select(previous));
    // The submission stopped at a wait whose signal the CPU gave while it was being replayed (vk_exec_xfer.c "events
    // the CPU signals"): it goes on now, in a submission of its own with copies taken after the signal, and that
    // submission's value is the one the game's fence stands for.
    if (n && vk_exec_event_at_sync() && vk_exec_held() && vk_exec_held_ready()) f = submit_sync(NULL, 0);
    if (PH.on && n) {
        if (!vk_exec_held()) ph_flush(&PH.after);
        else if (vk_exec_submit_seq - PH.since >= PH_MAX) ph_flush(&PH.capped);
    }
    return f;
}
static uint64_t submit_sync(const uint64_t *handles, int n) {
    return submit_sync_capture(handles, n, NULL);
}
int main(void) {
    Arena old={.id=101}, live={.id=102}, held={.id=103}; MotionOwnerSnapshot a={.id=1},b={.id=2},c={.id=3};
    uint64_t old_commands[]={77,88}, live_commands[]={77,99};
    VkUsnapRequest *first=capture(&old,&a,10),*second=capture(&live,&b,21),*parked=capture(&held,&c,40);
    // The request behind the parked operation has the same first handle and count as the canceled one.
    assert(!vk_usnap_request_select(parked));
    assert(submit_sync_capture(old_commands,2,first)==0);
    assert(old.freed&&a.freed&&!live.freed&&!b.freed&&!held.freed&&!c.freed);
    accept=1;expected=&live;U.fence=3;
    assert(submit_sync_capture(live_commands,2,second)==3);
    assert(U.arena==&live&&U.owners==&b&&U.reg[0].dropped&&U.inflight==1&&live.fence==3&&!b.freed);
    vk_regular_snapshot_release(U.arena);motion_owner_release(U.owners); U.arena=NULL;U.owners=NULL;
    expected=NULL; assert(submit_sync(live_commands,2)==3);
    assert(vk_usnap_request_select(NULL)==parked&&!held.freed&&!c.freed);
    vk_usnap_request_release(parked);assert(held.freed&&c.freed&&encounters==3);
    free(U.reg);
}
