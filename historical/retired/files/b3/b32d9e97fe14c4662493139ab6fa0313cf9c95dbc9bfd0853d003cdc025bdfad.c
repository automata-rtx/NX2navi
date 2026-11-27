#include "resource_command_effects.h"
#include "host.h"
#include "vk.h"
#include <stdlib.h>
#include <stdarg.h>
#include <stdio.h>
#include "platform/platform.h"

typedef struct EffectActual {
    struct EffectActual *next;
    RcInterval interval;
    uint64_t image;
    RcRegistryWrite hold;
    int prepared, recorded, visible, owned;
    RcRegistryBufferLocation native_buffer;
    int native_buffer_conflict;
    RcRegistryBufferLocation native_access;
    RcInterval native_access_interval;
    int native_access_conflict;
} EffectActual;
typedef struct SharedImageClaim {
    struct SharedImageClaim *next;
    RcInterval interval;
    uint64_t scene;
    RcRegistryWrite ticket;
    uint32_t refs,count,capacity;
    RcSourceRange *uncertain;
    uint32_t written_count,written_capacity;
    RcSourceRange *written;
    int executed,abandoned;
} SharedImageClaim;
static SharedImageClaim *shared_images;
static PlatMutex images_lock=PLAT_MUTEX_INIT;
static uint64_t image_requests,image_unique,mapped_image_requests,mapped_image_unique;
static uint64_t cpu_results_transferred;

static SharedImageClaim *shared_image_find(SharedImageClaim *p,RcInterval interval,uint64_t scene) {
    for(;p;p=p->next)
        if(p->scene==scene && p->interval.address==interval.address && p->interval.mapping==interval.mapping &&
           rc_range_equal(p->interval.range,interval.range)) return p;
    return NULL;
}

static SharedImageClaim *shared_image_take(RcSourceRange range,RcRegistryPosition position) {
    plat_mutex_lock(&images_lock);image_requests++;
    RcInterval interval={.address=range.offset,.range=range};
    SharedImageClaim *p=shared_image_find(shared_images,interval,position.scene);
    if(p) {
        if(p->ticket.id)rc_registry_image_producer_add(rc_registry_runtime(),p->ticket,position);
        p->refs++;plat_mutex_unlock(&images_lock);return p;
    }
    p=calloc(1,sizeof *p);
    if(!p)rt_fatal("resource effects: shared image allocation failed");
    p->interval=interval;p->scene=position.scene;p->refs=1;image_unique++;
    rc_registry_write_begin_at(rc_registry_runtime(),range,RC_REGISTRY_IMAGE,position,&p->ticket);
    if(p->ticket.id)rc_registry_image_producer_add(rc_registry_runtime(),p->ticket,position);
    p->next=shared_images;shared_images=p;plat_mutex_unlock(&images_lock);return p;
}
static void shared_image_part(RcSourceRange **parts,uint32_t *count,uint32_t *capacity,RcSourceRange range) {
    uint64_t lo=range.offset,hi=lo+range.size;
    for(uint32_t i=0;i<*count;) {
        RcSourceRange r=(*parts)[i];uint64_t end=r.offset+r.size;
        if(r.backing!=range.backing || end<lo || hi<r.offset){i++;continue;}
        if(r.offset<lo)lo=r.offset;if(end>hi)hi=end;
        (*parts)[i]=(*parts)[--*count];i=0;
    }
    if(*count==*capacity) {
        uint32_t n=*capacity?*capacity*2:4;
        void *v=realloc(*parts,(size_t)n*sizeof **parts);
        if(!v)rt_fatal("resource effects: shared image parts allocation failed");
        *parts=v;*capacity=n;
    }
    (*parts)[(*count)++]=(RcSourceRange){range.backing,lo,hi-lo};
}
static void shared_image_release(SharedImageClaim *p,EffectActual *actuals,int completed,int maybe) {
    plat_mutex_lock(&images_lock);
    for(EffectActual *a=actuals;a;a=a->next) if(a->recorded && !a->owned && (completed || maybe)) {
        p->executed=1;p->abandoned|=!completed;
        if(completed) {
            shared_image_part(&p->written,&p->written_count,&p->written_capacity,a->interval.range);
            if(!a->visible)shared_image_part(&p->uncertain,&p->count,&p->capacity,a->interval.range);
        }
    }
    if(--p->refs){plat_mutex_unlock(&images_lock);return;}
    SharedImageClaim **at=&shared_images;while(*at && *at!=p)at=&(*at)->next;
    if(*at!=p)rt_fatal("resource effects: shared image ownership lost");
    *at=p->next;
    if(p->ticket.id) {
        if(!p->executed)rc_registry_write_cancel(rc_registry_runtime(),p->ticket);
        else if(p->abandoned)rc_registry_write_abandon(rc_registry_runtime(),p->ticket,1);
        else if(rc_registry_write_submit(rc_registry_runtime(),p->ticket,p->scene)==RC_REGISTRY_OK) {
            if(rc_registry_write_complete_effects(rc_registry_runtime(),p->ticket,
                p->written,p->written_count,p->uncertain,p->count)!=RC_REGISTRY_OK)
                rc_registry_write_complete(rc_registry_runtime(),p->ticket,0);
        } else rc_registry_write_abandon(rc_registry_runtime(),p->ticket,1);
    }
    free(p->written);free(p->uncertain);free(p);plat_mutex_unlock(&images_lock);
}
typedef struct EffectClaim {
    struct EffectClaim *next;
    RcInterval effect, descriptor;
    RcRegistryWriterKind kind;
    uint64_t pinned_image;
    int opaque;
    RcRegistryWrite ticket;
    SharedImageClaim *shared;
    EffectActual *actual;
    EffectActual inline_actual;
    uint8_t inline_used, position_resolved;
} EffectClaim;
typedef struct EffectPartDisposition {
    struct EffectPartDisposition *next;
    void *part, *owner;
    int (*known_unhanded)(const void *);
    void (*release)(void *part, void *owner, int known_unhanded);
} EffectPartDisposition;

struct ResourceCommandEffects {
    RcRegistryPosition position;
    EffectPartDisposition *dispositions;
    EffectClaim *claims;
    RcRegistryWriteCompletion opaque;
    RcSourceRange *opaque_ranges;
    int emitted, opaque_resolved;
    uint32_t trace_opcode;
    uint64_t trace_program;
    const char *trace_guard_reason, *trace_guard_context;
    int trace_guard_stage;
    uint32_t trace_guard_detail;
    uint64_t trace_guard_addr, trace_guard_bytes, trace_guard_sequence;
};
static _Thread_local ResourceCommandEffects *current;

enum { OPAQUE_TRACE_CAPACITY = 4096 };
typedef struct {
    const char *reason, *context;
    int stage;
    uint32_t detail;
    uint64_t addr, bytes;
} OpaqueTraceCause;
typedef struct {
    uint64_t sequence, program;
    RcRegistryPosition position;
    RcRegistryWrite writer;
    OpaqueTraceCause first, last;
    uint32_t opcode, causes, emit_calls, recorded, resolve_calls, written, uncertain;
    int emitted, resolved, queued, settled, completed, maybe, result;
} OpaqueTrace;
static OpaqueTrace opaque_trace[OPAQUE_TRACE_CAPACITY];
static uint64_t opaque_trace_next;
static PlatMutex opaque_trace_lock = PLAT_MUTEX_INIT;

void rc_trace_opaque_cause(ResourceCommandEffects *e, const char *reason, int stage, uint32_t detail,
                           uint64_t addr, uint64_t bytes) {
    e->trace_guard_reason=reason; e->trace_guard_stage=stage; e->trace_guard_detail=detail;
    e->trace_guard_addr=addr; e->trace_guard_bytes=bytes;
}
const char *rc_trace_opaque_context(ResourceCommandEffects *e, const char *context) {
    const char *old=e->trace_guard_context;
    e->trace_guard_context=context;
    return old;
}
static OpaqueTrace *opaque_trace_current(const ResourceCommandEffects *e) {
    if (!e->trace_guard_sequence) return NULL;
    OpaqueTrace *t=&opaque_trace[(e->trace_guard_sequence-1)%OPAQUE_TRACE_CAPACITY];
    return t->sequence==e->trace_guard_sequence?t:NULL;
}
static void opaque_trace_declaration(ResourceCommandEffects *e) {
    if (!e->opaque.ticket.id) return;
    const OpaqueTraceCause cause={
        e->trace_guard_reason?e->trace_guard_reason:"untagged",
        e->trace_guard_context?e->trace_guard_context:"none",
        e->trace_guard_stage,e->trace_guard_detail,e->trace_guard_addr,e->trace_guard_bytes};
    plat_mutex_lock(&opaque_trace_lock);
    if (!e->trace_guard_sequence) {
        e->trace_guard_sequence=++opaque_trace_next;
        opaque_trace[(e->trace_guard_sequence-1)%OPAQUE_TRACE_CAPACITY]=(OpaqueTrace){
            .sequence=e->trace_guard_sequence,.program=e->trace_program,.opcode=e->trace_opcode,
            .position=e->position,.writer=e->opaque.ticket,.first=cause};
    }
    OpaqueTrace *t=opaque_trace_current(e);
    if (t) {t->last=cause;t->causes++;}
    plat_mutex_unlock(&opaque_trace_lock);
    rc_trace_opaque_cause(e,NULL,-1,0,0,0);
}
enum { GUARD_EMIT, GUARD_RECORD, GUARD_RESOLVE, GUARD_QUEUE, GUARD_SETTLE };
static void opaque_trace_state(const ResourceCommandEffects *e, int action, int complete, int maybe, int result) {
    if (!e->opaque.ticket.id || !e->trace_guard_sequence) return;
    plat_mutex_lock(&opaque_trace_lock);
    OpaqueTrace *t=opaque_trace_current(e);
    if (t) {
        t->emitted=e->emitted;t->resolved=e->opaque_resolved;
        t->written=e->opaque.written_count;t->uncertain=e->opaque.uncertain_count;
        t->emit_calls+=action==GUARD_EMIT;t->recorded+=action==GUARD_RECORD;t->resolve_calls+=action==GUARD_RESOLVE;
        t->queued|=action==GUARD_QUEUE;
        if (action==GUARD_SETTLE) {t->settled=1;t->completed=complete;t->maybe=maybe;t->result=result;}
    }
    plat_mutex_unlock(&opaque_trace_lock);
}
void rc_trace_opaque_report(RcRegistryPosition read, RcRegistryPosition author, RcRegistryWrite writer) {
    OpaqueTrace found={0};
    plat_mutex_lock(&opaque_trace_lock);
    const uint64_t n=opaque_trace_next<OPAQUE_TRACE_CAPACITY?opaque_trace_next:OPAQUE_TRACE_CAPACITY;
    for (uint64_t i=0;i<n;i++) {
        const OpaqueTrace *t=&opaque_trace[(opaque_trace_next-1-i)%OPAQUE_TRACE_CAPACITY];
        if (t->writer.id==writer.id && t->writer.index==writer.index &&
            !rc_registry_position_compare(t->position,author)) {found=*t;break;}
    }
    plat_mutex_unlock(&opaque_trace_lock);
    rt_log("vk: command opaque author read=%llu/%llu author=%llu/%llu writer=%llu/%u found=%u history=%llu/%u",
        (unsigned long long)read.scene,(unsigned long long)read.ordinal,(unsigned long long)author.scene,
        (unsigned long long)author.ordinal,(unsigned long long)writer.id,writer.index,found.sequence!=0,
        (unsigned long long)n,OPAQUE_TRACE_CAPACITY);
    if (!found.sequence) return;
    rt_log("vk: command opaque author read=%llu/%llu author=%llu/%llu writer=%llu/%u opcode=%u program=%llu "
           "first=%s context=%s stage=%d detail=%u args=%#llx/%#llx last=%s context=%s stage=%d detail=%u args=%#llx/%#llx calls=%u "
           "emitted=%d emit-calls=%u record-calls=%u resolved=%d resolve-calls=%u written=%u uncertain=%u "
           "queued=%d settled=%d completed=%d may-execute=%d settlement=%d",
        (unsigned long long)read.scene,(unsigned long long)read.ordinal,(unsigned long long)author.scene,
        (unsigned long long)author.ordinal,(unsigned long long)writer.id,writer.index,found.opcode,
        (unsigned long long)found.program,found.first.reason,found.first.context,found.first.stage,found.first.detail,
        (unsigned long long)found.first.addr,(unsigned long long)found.first.bytes,found.last.reason,found.last.context,
        found.last.stage,found.last.detail,(unsigned long long)found.last.addr,(unsigned long long)found.last.bytes,found.causes,
        found.emitted,found.emit_calls,found.recorded,found.resolved,found.resolve_calls,found.written,found.uncertain,
        found.queued,found.settled,found.completed,found.maybe,found.result);
}

int rc_trace_image_producer_range(RcSourceRange range);
void rc_trace_image_producer_event(RcRegistryPosition, RcRegistryImageBinding, const char *, ...)
    __attribute__((format(printf, 3, 4)));

/* This receipt ring records observation only. No retained authority or registry callback is held here. */
enum { TRACE_IMAGE_EVENTS = 2048, TRACE_IMAGE_TERMINAL_EVENTS = 40 };
typedef struct {
    RcRegistryPosition output;
    RcRegistryImageBinding binding;
    char message[384];
} TraceImageProducerEvent;
static TraceImageProducerEvent trace_image_events[TRACE_IMAGE_EVENTS];
static PlatMutex trace_image_lock = PLAT_MUTEX_INIT;
static PlatOnce trace_image_once = PLAT_ONCE_INIT;
static uint64_t trace_image_address, trace_image_offset, trace_image_count;

static void trace_image_init(void *unused) {
    (void)unused;
    const char *address = getenv("NX2NAVI_IMAGE_PRODUCER_TRACE_ADDRESS");
    const char *offset = getenv("NX2NAVI_IMAGE_PRODUCER_TRACE_OFFSET");
    if (address) trace_image_address = strtoull(address, NULL, 0);
    if (offset) trace_image_offset = strtoull(offset, NULL, 0);
}

static int trace_image_contains(RcSourceRange range, uint64_t address) {
    return address && address >= range.offset && address - range.offset < range.size;
}

int rc_trace_image_producer_range(RcSourceRange range) {
    plat_once(&trace_image_once, trace_image_init, NULL);
    return trace_image_contains(range, trace_image_address) || trace_image_contains(range, trace_image_offset);
}

void rc_trace_image_producer_origin(ResourceCommandEffects *effects, uint32_t opcode, uint64_t program) {
    effects->trace_opcode = opcode;
    effects->trace_program = program;
}

void rc_trace_image_producer_event(RcRegistryPosition output, RcRegistryImageBinding binding,
                                   const char *format, ...) {
    if (!rc_registry_position_valid(output)) return;
    TraceImageProducerEvent event = {.output = output, .binding = binding};
    va_list args;
    va_start(args, format);
    vsnprintf(event.message, sizeof event.message, format, args);
    va_end(args);
    plat_mutex_lock(&trace_image_lock);
    trace_image_events[trace_image_count++ % TRACE_IMAGE_EVENTS] = event;
    plat_mutex_unlock(&trace_image_lock);
}

void rc_trace_image_producer_report(RcRegistryPosition read, RcRegistryPosition output,
                                    RcRegistryImageBinding winner) {
    plat_once(&trace_image_once, trace_image_init, NULL);
    if ((!trace_image_address && !trace_image_offset) || !winner.hold.id || !rc_registry_position_valid(output))
        return;
    TraceImageProducerEvent kept[TRACE_IMAGE_TERMINAL_EVENTS];
    uint32_t count = 0, matches = 0, exact = 0;
    plat_mutex_lock(&trace_image_lock);
    const uint64_t end = trace_image_count, begin = end > TRACE_IMAGE_EVENTS ? end - TRACE_IMAGE_EVENTS : 0;
    for (uint64_t i = end; i > begin;) {
        const TraceImageProducerEvent *event = &trace_image_events[--i % TRACE_IMAGE_EVENTS];
        if (rc_registry_position_compare(event->output, output)) continue;
        ++matches;
        exact += event->binding.image == winner.image && event->binding.hold.id == winner.hold.id &&
                 event->binding.hold.index == winner.hold.index;
        if (count < TRACE_IMAGE_TERMINAL_EVENTS) kept[count++] = *event;
    }
    plat_mutex_unlock(&trace_image_lock);
    rt_log("vk: image producer tentative read=%llu/%llu output %llu/%llu selected=%#llx hold=%llu/%u "
           "events=%u shown=%u exact=%u history-overwritten=%u",
           (unsigned long long)read.scene, (unsigned long long)read.ordinal,
           (unsigned long long)output.scene, (unsigned long long)output.ordinal,
           (unsigned long long)winner.image, (unsigned long long)winner.hold.id, winner.hold.index,
           matches, count, exact, (unsigned)(begin != 0));
    while (count) {
        const TraceImageProducerEvent *event = &kept[--count];
        rt_log("vk: image producer tentative read=%llu/%llu output %llu/%llu image=%#llx hold=%llu/%u %s",
               (unsigned long long)read.scene, (unsigned long long)read.ordinal,
               (unsigned long long)output.scene, (unsigned long long)output.ordinal,
               (unsigned long long)event->binding.image, (unsigned long long)event->binding.hold.id,
               event->binding.hold.index, event->message);
    }
}
static RcInterval guest_interval(RcSourceRange range) {
    return (RcInterval){.address=range.offset,.range=range};
}
static int interval_valid(RcInterval interval) {
    return rc_range_valid(interval.range) && interval.range.size<=UINT64_MAX-interval.address;
}
static int contains(RcInterval outer,RcInterval inner) {
    return interval_valid(inner) && outer.mapping==inner.mapping && outer.range.backing==inner.range.backing &&
        inner.address>=outer.address && inner.range.offset>=outer.range.offset &&
        inner.address-outer.address==inner.range.offset-outer.range.offset &&
        inner.range.offset+inner.range.size<=outer.range.offset+outer.range.size;
}
static RcRegistryWrite image_ticket(const EffectClaim *claim) {
    if (claim->shared) return claim->shared->ticket;
    return claim->kind==RC_REGISTRY_IMAGE ? claim->ticket : (RcRegistryWrite){0};
}
static void invalidate_image_position(EffectClaim *claim) {
    if (claim->position_resolved) rc_registry_image_producer_invalidate(rc_registry_runtime(),image_ticket(claim));
}

static RcRegistryResult shared_image_take_mapped(EffectClaim *claims,RcRegistryWriteExtent *extents,
                                                RcRegistryWrite *tickets,RcRegistryPosition position) {
    SharedImageClaim *pending=NULL;
    uint32_t missing=0;
    RcRegistryResult result=RC_REGISTRY_OK;
    plat_mutex_lock(&images_lock);
    for (EffectClaim *c=claims;c;c=c->next) {
        SharedImageClaim *p=shared_image_find(shared_images,c->effect,position.scene);
        if (!p) p=shared_image_find(pending,c->effect,position.scene);
        if (!p) {
            p=calloc(1,sizeof *p);
            if (!p) {result=RC_REGISTRY_CAPACITY;break;}
            p->interval=c->effect;
            p->scene=position.scene;
            p->next=pending;
            pending=p;
            extents[missing++]=(RcRegistryWriteExtent){c->effect.range,RC_REGISTRY_IMAGE};
        }
        c->shared=p;
    }
    // Admit every new extent together. Reused groups get their additional positions only after admission succeeds.
    if (result==RC_REGISTRY_OK && missing)
        result=rc_registry_write_begin_extents(rc_registry_runtime(),extents,missing,position,tickets);
    while (pending) {
        SharedImageClaim *p=pending;
        pending=p->next;
        if (result==RC_REGISTRY_OK) {
            p->ticket=tickets[--missing];
            p->next=shared_images;
            shared_images=p;
            mapped_image_unique++;
        } else free(p);
    }
    if (result==RC_REGISTRY_OK) for (EffectClaim *c=claims;c;c=c->next) {
        // On position-capacity refusal the registry keeps the whole group conservative.
        rc_registry_image_producer_add(rc_registry_runtime(),c->shared->ticket,position);
        c->shared->refs++;
        mapped_image_requests++;
    }
    plat_mutex_unlock(&images_lock);
    return result;
}

ResourceCommandEffects *resource_effects_create(RcRegistryPosition position) {
    ResourceCommandEffects *e=calloc(1,sizeof *e);
    if (!e) rt_fatal("resource effects: allocation failed");
    e->position=position;
    return e;
}
void resource_effects_add(ResourceCommandEffects *e,RcSourceRange effect,RcSourceRange descriptor,
                          RcRegistryWriterKind kind) {
    EffectClaim *c=calloc(1,sizeof *c);
    if (!c) rt_fatal("resource effects: claim allocation failed");
    c->effect=guest_interval(effect);c->descriptor=guest_interval(descriptor);c->kind=kind;
    if (effect.size) {
        if(kind==RC_REGISTRY_IMAGE)c->shared=shared_image_take(effect,e->position);
        else rc_registry_write_begin_at(rc_registry_runtime(),effect,kind,e->position,&c->ticket);
    }
    c->next=e->claims;e->claims=c;
}
void resource_effects_empty(ResourceCommandEffects *e,RcSourceRange descriptor) {
    resource_effects_add(e,(RcSourceRange){0},descriptor,RC_REGISTRY_BUFFER);
}
static RcRegistryResult add_intervals(ResourceCommandEffects *e,const RcInterval *effects,uint32_t effect_count,
                                      const RcInterval *descriptors,uint32_t descriptor_count,
                                      RcRegistryWriterKind kind,uint64_t pinned_image,RcRegistryBufferPhaseExtent *phase) {
    if (!e || !rc_registry_position_valid(e->position) || !descriptors || !descriptor_count || (effect_count && !effects) ||
        (kind!=RC_REGISTRY_IMAGE && kind!=RC_REGISTRY_BUFFER) || (!effect_count && kind!=RC_REGISTRY_BUFFER))
        return RC_REGISTRY_INVALID;
    for (uint32_t i=0;i<descriptor_count;i++)
        if (!descriptors[i].mapping || !interval_valid(descriptors[i]) ||
            descriptors[i].range.backing==RC_GUEST_COMPATIBILITY_BACKING) return RC_REGISTRY_INVALID;
    RcRegistryWriteExtent *extents=effect_count?malloc((size_t)effect_count*sizeof *extents):NULL;
    RcRegistryWrite *tickets=effect_count?malloc((size_t)effect_count*sizeof *tickets):NULL;
    RcRegistryResult result=effect_count && (!extents || !tickets)?RC_REGISTRY_CAPACITY:RC_REGISTRY_OK;
    EffectClaim *claims=NULL,**tail=&claims;
    for (uint32_t i=0;i<effect_count && result==RC_REGISTRY_OK;i++) {
        uint32_t descriptor=0;
        while (descriptor<descriptor_count && !contains(descriptors[descriptor],effects[i])) descriptor++;
        if (descriptor==descriptor_count) {result=RC_REGISTRY_INVALID;break;}
        EffectClaim *claim=calloc(1,sizeof *claim);
        if (!claim) {result=RC_REGISTRY_CAPACITY;break;}
        extents[i]=(RcRegistryWriteExtent){effects[i].range,kind};
        claim->effect=effects[i];claim->descriptor=descriptors[descriptor];claim->kind=kind;
        claim->pinned_image=pinned_image;
        *tail=claim;tail=&claim->next;
    }
    if (kind==RC_REGISTRY_BUFFER) for (uint32_t i=0;i<descriptor_count && result==RC_REGISTRY_OK;i++) {
        // A proven unwritten interval still needs to match the complete descriptor presented by recording.
        EffectClaim *claim=claims;
        while (claim && !contains(claim->descriptor,descriptors[i])) claim=claim->next;
        if (claim) continue;
        claim=calloc(1,sizeof *claim);
        if (!claim) {result=RC_REGISTRY_CAPACITY;break;}
        claim->descriptor=descriptors[i];claim->kind=kind;
        *tail=claim;tail=&claim->next;
    }
    if (result==RC_REGISTRY_OK && effect_count)
        result=kind==RC_REGISTRY_IMAGE ? shared_image_take_mapped(claims,extents,tickets,e->position) :
            rc_registry_write_begin_extents(rc_registry_runtime(),extents,effect_count,e->position,tickets);
    if (result==RC_REGISTRY_OK && phase) {
        for (uint32_t i=0;i<effect_count;i++) phase[i]=(RcRegistryBufferPhaseExtent){tickets[i],effects[i]};
        RcRegistryPosition read={e->position.scene,e->position.ordinal-1};
        result=rc_registry_buffer_phase_bind(rc_registry_runtime(),phase,effect_count,read);
        if (result!=RC_REGISTRY_OK) {
            rc_registry_write_cancel_extents(rc_registry_runtime(),tickets,effect_count);
            memset(phase,0,(size_t)effect_count*sizeof *phase);
        }
    }
    if (result==RC_REGISTRY_OK) {
        EffectClaim *claim=claims;
        for (uint32_t i=0;kind==RC_REGISTRY_BUFFER && i<effect_count;i++,claim=claim->next)
            claim->ticket=tickets[i];
        *tail=e->claims;e->claims=claims;
    } else while (claims) {
        EffectClaim *next=claims->next;
        free(claims);claims=next;
    }
    free(extents);free(tickets);
    return result;
}

RcRegistryResult resource_effects_add_intervals(ResourceCommandEffects *e,const RcInterval *effects,uint32_t effect_count,
                                               const RcInterval *descriptors,uint32_t descriptor_count,
                                               RcRegistryWriterKind kind) {
    return add_intervals(e,effects,effect_count,descriptors,descriptor_count,kind,0,NULL);
}

RcRegistryResult resource_effects_add_buffer_phase(ResourceCommandEffects *e,const RcInterval *intervals,
                                                   uint32_t count,RcRegistryBufferPhaseExtent *phase) {
    if (!phase || !count || !e || !(e->position.ordinal&1)) return RC_REGISTRY_INVALID;
    memset(phase,0,(size_t)count*sizeof *phase);
    return add_intervals(e,intervals,count,intervals,count,RC_REGISTRY_BUFFER,0,phase);
}

RcRegistryResult resource_effects_add_pinned_image(ResourceCommandEffects *e,uint64_t image,
                                                 const RcInterval *intervals,uint32_t count) {
    if(!image)return RC_REGISTRY_INVALID;
    return add_intervals(e,intervals,count,intervals,count,RC_REGISTRY_IMAGE,image,NULL);
}
void resource_effects_opaque(ResourceCommandEffects *e) {
    if (resource_effects_opaque_intervals(e, NULL) != RC_REGISTRY_OK) rc_registry_fail_closed(rc_registry_runtime());
    for(EffectClaim *c=e->claims;c;c=c->next)if(c->opaque)return;
    RcSourceRange domain={RC_GUEST_COMPATIBILITY_BACKING,0,UINT64_MAX};
    resource_effects_add(e,domain,domain,RC_REGISTRY_UNKNOWN);e->claims->opaque=1;
}
RcRegistryResult resource_effects_opaque_intervals(ResourceCommandEffects *e,RcRegistryWrite *out) {
    if (out) *out=(RcRegistryWrite){0};
    if (!e) return RC_REGISTRY_INVALID;
    RcRegistryResult result=RC_REGISTRY_OK;
    if (!e->opaque.ticket.id)
        result=rc_registry_write_guard_begin_reason_at(rc_registry_runtime(), RC_REGISTRY_UNKNOWN, e->position,
                                                       RC_REGISTRY_GUARD_COMMAND_OPAQUE, &e->opaque.ticket);
    if (result==RC_REGISTRY_OK) opaque_trace_declaration(e);
    if (out) *out=e->opaque.ticket;
    return result;
}
RcRegistryResult resource_effects_resolve_opaque_intervals(const RcSourceRange *written,uint32_t written_count,
                                                          const RcSourceRange *uncertain,uint32_t uncertain_count) {
    if (!current || !current->opaque.ticket.id || (written_count && !written) || (uncertain_count && !uncertain))
        return RC_REGISTRY_INVALID;
    size_t count=(size_t)written_count+uncertain_count;
    RcSourceRange *copy=count?malloc(count*sizeof *copy):NULL;
    if (count && !copy) return RC_REGISTRY_CAPACITY;
    for (uint32_t i=0;i<written_count;i++) copy[i]=written[i];
    for (uint32_t i=0;i<uncertain_count;i++) copy[(size_t)written_count+i]=uncertain[i];
    free(current->opaque_ranges);
    current->opaque_ranges=copy;
    current->opaque.written=copy;
    current->opaque.written_count=written_count;
    current->opaque.uncertain=copy?copy+written_count:NULL;
    current->opaque.uncertain_count=uncertain_count;
    current->opaque_resolved=1;
    opaque_trace_state(current,GUARD_RESOLVE,0,0,0);
    return RC_REGISTRY_OK;
}
int resource_effects_read_allowed_range(const ResourceCommandEffects *e,RcSourceRange range) {
    if (!rc_range_valid(range)) return 0;
    if (e && e->opaque.ticket.id && range.backing!=RC_GUEST_COMPATIBILITY_BACKING) return 0;
    for (EffectClaim *c=e?e->claims:NULL;c;c=c->next)
        if (rc_range_overlap(c->effect.range,range)) return 0;
    return 1;
}
int resource_effects_read_allowed(const ResourceCommandEffects *e,uint64_t addr,uint64_t size) {
    return resource_effects_read_allowed_range(e,(RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING,addr,size});
}
ResourceCommandEffects *resource_effects_enter(ResourceCommandEffects *e) {
    ResourceCommandEffects *old=current;current=e;return old;
}
void resource_effects_leave(ResourceCommandEffects *previous) {current=previous;}
void resource_effects_emitted(void) {
    if(current) {
        current->emitted=1;
        opaque_trace_state(current,GUARD_EMIT,0,0,0);
    }
}

void resource_effects_retain_part_disposition(void *part, int (*known_unhanded)(const void *),
    void *owner, void (*release)(void *part, void *owner, int known_unhanded)) {
    if (!current || !current->emitted || !part || !known_unhanded || !owner || !release ||
        (current->dispositions && current->dispositions->part != part))
        rt_fatal("resource effects: invalid recorded native part disposition");
    EffectPartDisposition *disposition = malloc(sizeof *disposition);
    if (!disposition) rt_fatal("resource effects: allocating recorded native part disposition");
    *disposition = (EffectPartDisposition){current->dispositions, part, owner, known_unhanded, release};
    current->dispositions = disposition;
}
int resource_effects_before_emission(const ResourceCommandEffects *e) {return e && !e->emitted;}
int resource_effects_unrecorded(const ResourceCommandEffects *e) {
    if (!resource_effects_before_emission(e)) return 0;
    for (const EffectClaim *claim = e->claims; claim; claim = claim->next)
        for (const EffectActual *actual = claim->actual; actual; actual = actual->next)
            if (actual->recorded) return 0;
    return 1;
}
static EffectActual *actual(EffectClaim *c,uint64_t image,RcInterval interval,int visible) {
    RcSourceRange input=interval.range, effect=c->effect.range;
    if (input.backing!=effect.backing || interval.mapping!=c->effect.mapping) return NULL;
    uint64_t lo=input.offset>effect.offset?input.offset:effect.offset;
    uint64_t hi=input.offset+input.size<effect.offset+effect.size?input.offset+input.size:effect.offset+effect.size;
    if (hi<=lo) return NULL;
    invalidate_image_position(c);
    for (EffectActual *a=c->actual;a;a=a->next)
        if (a->image==image && a->interval.range.offset==lo && a->interval.range.size==hi-lo) {
            a->visible &= visible;a->prepared=1;return a;
        }
    EffectActual *a=c->inline_used?calloc(1,sizeof *a):&c->inline_actual;
    if (!a) rt_fatal("resource effects: actual range allocation failed");
    c->inline_used=1;
    a->image=image;
    a->interval=(RcInterval){interval.address+(lo-input.offset),interval.mapping,{effect.backing,lo,hi-lo}};
    a->visible=visible;a->prepared=1;
    a->next=c->actual;c->actual=a;return a;
}
void resource_effects_opaque_commit(void) {
    for(EffectClaim *c=current?current->claims:NULL;c;c=c->next)if(c->opaque) {
        EffectActual *a=actual(c,0,c->effect,0);if(a)a->recorded=1;
    }
}
static int prepare_claim_matches(const EffectClaim *claim,uint64_t image,RcRegistryWriterKind kind,int pinned) {
    return claim->kind==kind && (claim->pinned_image==image || (!claim->pinned_image && !pinned));
}

static int prepare_intervals(uint64_t image,const RcInterval *intervals,uint32_t count,int visible,
                             RcRegistryWriterKind kind,int pinned) {
    if (!current || !intervals || !count) return 0;
    // Validate all legs before adopting any. A recycled mapping anywhere in the actual vector refuses the vector.
    for (uint32_t i=0;i<count;i++) {
        EffectClaim *claim=current->claims;
        while (claim && (!prepare_claim_matches(claim,image,kind,pinned) ||
                         !contains(claim->descriptor,intervals[i]))) claim=claim->next;
        if (!claim) return 0;
    }
    for (uint32_t i=0;i<count;i++)
        for (EffectClaim *c=current->claims;c;c=c->next)
            if (prepare_claim_matches(c,image,kind,pinned) && contains(c->descriptor,intervals[i]))
                actual(c,image,intervals[i],visible);
    return 1;
}
int resource_effects_buffer_prepare_intervals(const RcInterval *intervals,uint32_t count,int visible) {
    return prepare_intervals(0,intervals,count,visible,RC_REGISTRY_BUFFER,0);
}
int resource_effects_buffer_prepare(uint64_t addr,uint64_t size,int visible) {
    RcInterval interval=guest_interval((RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING,addr,size});
    return prepare_intervals(0,&interval,1,visible,RC_REGISTRY_BUFFER,0);
}
void resource_effects_buffer_prepare_native(const RcInterval *intervals, uint32_t count, uint64_t address,
                                            RcRegistryBufferLocation location) {
    if (!current || !location.allocation) return;
    for (EffectClaim *c=current->claims;c;c=c->next) {
        if (c->kind!=RC_REGISTRY_BUFFER || c->opaque || !c->effect.mapping || !c->ticket.id) continue;
        for (uint32_t i=0;i<count;i++) {
            if (!contains(intervals[i],c->effect) || c->effect.address<address) continue;
            uint64_t delta=c->effect.address-address;
            if (delta>UINT64_MAX-location.offset) continue;
            for (EffectActual *a=c->actual;a;a=a->next) {
                if (a->prepared && a->interval.address==c->effect.address &&
                    rc_range_equal(a->interval.range,c->effect.range)) {
                    RcRegistryBufferLocation tagged=location;
                    tagged.offset+=delta;
                    if (a->native_buffer.allocation && (a->native_buffer.allocation!=tagged.allocation ||
                        a->native_buffer.incarnation!=tagged.incarnation || a->native_buffer.offset!=tagged.offset))
                        a->native_buffer_conflict=1;
                    a->native_buffer=tagged;
                }
            }
        }
    }
}
void resource_effects_buffer_access_native(const RcInterval *intervals, uint32_t count, uint64_t address,
                                           RcRegistryBufferLocation location) {
    if (!current || !intervals || !count || !location.allocation) return;
    for (EffectClaim *c=current->claims;c;c=c->next) {
        if (c->kind!=RC_REGISTRY_BUFFER || c->opaque || !c->ticket.id) continue;
        for (uint32_t i=0;i<count;i++) {
            RcInterval mapped;
            uint64_t target_address=c->effect.address, target_size=c->effect.range.size;
            if (c->effect.mapping) {
                if (!contains(intervals[i],c->effect) || target_address<address) continue;
                mapped=c->effect;
            } else if (c->effect.range.backing==RC_GUEST_COMPATIBILITY_BACKING) {
                if (target_address<address || target_address-address>intervals[i].range.size ||
                    target_size>intervals[i].range.size-(target_address-address) ||
                    target_address<intervals[i].address || target_size>UINT64_MAX-target_address ||
                    intervals[i].address>UINT64_MAX-intervals[i].range.size ||
                    target_address+target_size>intervals[i].address+intervals[i].range.size ||
                    target_address-intervals[i].address>UINT64_MAX-intervals[i].range.offset) continue;
                uint64_t delta_range=target_address-intervals[i].address;
                mapped=(RcInterval){target_address,intervals[i].mapping,
                    {intervals[i].range.backing,intervals[i].range.offset+delta_range,target_size}};
            } else continue;
            uint64_t delta=target_address-address;
            if (delta>UINT64_MAX-location.offset) continue;
            for (EffectActual *a=c->actual;a;a=a->next) {
                if (a->prepared && a->interval.address==c->effect.address &&
                    rc_range_equal(a->interval.range,c->effect.range)) {
                    RcRegistryBufferLocation tagged=location;
                    tagged.offset+=delta;
                    if (a->native_access.allocation && (a->native_access.allocation!=tagged.allocation ||
                        a->native_access.incarnation!=tagged.incarnation || a->native_access.offset!=tagged.offset ||
                        a->native_access_interval.mapping!=mapped.mapping ||
                        !rc_range_equal(a->native_access_interval.range,mapped.range)))
                        a->native_access_conflict=1;
                    a->native_access=tagged;
                    a->native_access_interval=mapped;
                }
            }
        }
    }
}
void resource_effects_buffers_commit(void) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_BUFFER)
            for (EffectActual *a=c->actual;a;a=a->next) if (a->prepared) {
                if (!a->recorded && a->native_buffer.allocation && !a->native_buffer_conflict)
                    rc_registry_buffer_write_record(rc_registry_runtime(),c->ticket,
                        (RcRegistryBufferSpan){a->interval,a->native_buffer},current->position);
                a->recorded=1;
            }
}
static EffectClaim *result_claim(RcInterval interval) {
    EffectClaim *match = NULL;
    for (EffectClaim *claim = current->claims; claim; claim = claim->next) {
        if (claim->kind != RC_REGISTRY_BUFFER || claim->opaque || !claim->ticket.id || claim->actual ||
            claim->effect.range.size != interval.range.size || !contains(claim->effect, interval)) continue;
        if (match) return NULL;
        match = claim;
    }
    return match;
}

int resource_effects_buffer_result_take(uint64_t address, uint64_t size, const RcInterval *intervals,
                                        uint32_t count, RcRegistryWrite *raw, RcRegistryWrite *mapped) {
    if (!current || !size || size > UINT64_MAX - address || !intervals || !count || !raw || !mapped) return 0;
    RcInterval compatibility_range = guest_interval((RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING, address, size});
    EffectClaim *compatibility = result_claim(compatibility_range);
    if (!compatibility) return 0;
    uint64_t cursor = address, end = address + size;
    for (uint32_t i = 0; i < count; ++i) {
        const RcInterval *part = &intervals[i];
        if (!part->mapping || part->range.backing == RC_GUEST_COMPATIBILITY_BACKING || part->address != cursor ||
            !part->range.size || part->range.size > end - cursor || !result_claim(*part)) return 0;
        cursor += part->range.size;
    }
    if (cursor != end) return 0;
    *raw = compatibility->ticket;
    compatibility->ticket = (RcRegistryWrite){0};
    for (uint32_t i = 0; i < count; ++i) {
        EffectClaim *claim = result_claim(intervals[i]);
        mapped[i] = claim->ticket;
        claim->ticket = (RcRegistryWrite){0};
    }
    __atomic_fetch_add(&cpu_results_transferred, 1, __ATOMIC_RELAXED);
    return 1;
}

int resource_effects_image_prepare_intervals(uint64_t image,const RcInterval *intervals,uint32_t count) {
    return prepare_intervals(image,intervals,count,0,RC_REGISTRY_IMAGE,0);
}
int resource_effects_image_prepare(uint64_t image,uint64_t addr,uint64_t size) {
    RcInterval interval=guest_interval((RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING,addr,size});
    return prepare_intervals(image,&interval,1,0,RC_REGISTRY_IMAGE,0);
}
int resource_effects_image_prepare_pinned(uint64_t image,const RcInterval *intervals,uint32_t count) {
    if (!image) return 0;
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->pinned_image==image)
            return prepare_intervals(image,intervals,count,0,RC_REGISTRY_IMAGE,1) ? 1 : -1;
    return 0;
}
void resource_effects_image_written_interval(uint64_t image,RcInterval interval) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_IMAGE)
            for (EffectActual *a=c->actual;a;a=a->next)
                if (a->image==image && contains(interval,a->interval)) {
                    a->recorded=1;a->owned=0;
                    invalidate_image_position(c);
                }
}
void resource_effects_image_written(uint64_t image,uint64_t addr) {
    resource_effects_image_written_interval(image,guest_interval((RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING,addr,UINT64_MAX-addr}));
}
static EffectActual *owned_image_effect(EffectClaim *claim, uint64_t image, RcRegistryImageWriteExtent extent) {
    if (claim->kind != RC_REGISTRY_IMAGE || !claim->shared || !claim->shared->ticket.id || claim->position_resolved ||
        !contains(claim->effect, extent.interval) || !rc_range_equal(claim->effect.range, extent.interval.range))
        return NULL;
    EffectActual *actual = NULL;
    for (EffectActual *candidate = claim->actual; candidate; candidate = candidate->next) {
        if (!candidate->recorded) continue;
        if (actual || !candidate->owned || candidate->image != image || candidate->hold.id != extent.hold.id ||
            candidate->hold.index != extent.hold.index || !contains(candidate->interval, extent.interval)) return NULL;
        actual = candidate;
    }
    return actual;
}

int resource_effects_image_emitted_intervals(uint64_t image, const RcInterval *intervals, const RcRegistryWrite *holds,
                                              uint32_t count, RcRegistryPosition output, int first_write) {
    if (!current || rc_registry_position_compare(output, current->position) || !count || !image) return 0;
    RcRegistry *registry = rc_registry_runtime();
    for (uint32_t i = 0; i < count; i++) {
        const RcRegistryImageWriteExtent extent = {intervals[i], holds[i]};
        int emitted = 0;
        for (EffectClaim *claim = current->claims; claim && !emitted; claim = claim->next) {
            if (owned_image_effect(claim, image, extent))
                emitted = rc_registry_image_hold_recorded(registry, claim->shared->ticket,
                    (RcRegistryImageBinding){image, extent.hold}, output, first_write);
        }
        if (!emitted) return 0;
    }
    return 1;
}

void resource_effects_image_unchanged_extent(uint64_t image, RcRegistryImageWriteExtent extent,
                                             RcRegistryPosition output) {
    if (!current || !image || !extent.hold.id || rc_registry_position_compare(output, current->position)) return;
    RcRegistry *registry = rc_registry_runtime();
    for (EffectClaim *claim = current->claims; claim; claim = claim->next) {
        EffectActual *actual = owned_image_effect(claim, image, extent);
        if (!actual) continue;
        RcRegistryWrite ticket = claim->shared->ticket;
        if (rc_registry_image_hold_recorded(registry, ticket, (RcRegistryImageBinding){image, extent.hold}, output, 0) &&
            rc_registry_image_producer_resolve(registry, ticket, output, NULL, 1) == RC_REGISTRY_OK) {
            // This mapping received no logical write even if the native command ran for its other mappings.
            actual->recorded = actual->owned = 0;
            claim->position_resolved = 1;
            return;
        }
    }
}

void resource_effects_image_owned_interval(uint64_t image,RcInterval interval,RcRegistryWrite hold) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_IMAGE)
            for (EffectActual *a=c->actual;a;a=a->next)
                if (a->image==image && contains(interval,a->interval) && a->recorded) {
                    a->owned=1;a->hold=hold;
                    invalidate_image_position(c);
                }
}
void resource_effects_image_owned(uint64_t image,uint64_t addr,RcRegistryWrite hold) {
    resource_effects_image_owned_interval(image,guest_interval((RcSourceRange){RC_GUEST_COMPATIBILITY_BACKING,addr,UINT64_MAX-addr}),hold);
}
void resource_effects_image_record_extents(uint64_t image,const RcRegistryImageWriteExtent *extents,uint32_t count) {
    if (!image || !extents) return;
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next) {
        if (c->kind!=RC_REGISTRY_IMAGE || !c->effect.mapping || (c->pinned_image && c->pinned_image!=image)) continue;
        for (uint32_t i=0;i<count;i++) {
            if (!contains(extents[i].interval,c->effect)) continue;
            EffectActual *a=actual(c,image,c->effect,0);
            if (a) {
                a->recorded=1;
                a->hold=extents[i].hold;
                a->owned=a->hold.id!=0;
            }
            break;
        }
    }
}
void resource_effects_cancel_unissued_image(ResourceCommandEffects *e, uint64_t image) {
    if (!e || !image) return;
    for (EffectClaim *c = e->claims; c; c = c->next) {
        if (c->kind != RC_REGISTRY_IMAGE || c->pinned_image != image || c->position_resolved) continue;
        int recorded = 0;
        for (const EffectActual *a = c->actual; a; a = a->next) recorded |= a->recorded;
        if (recorded) continue; // An earlier issued phase can share this exact output.
        RcRegistryWrite writer = image_ticket(c);
        if (writer.id &&
            rc_registry_image_producer_resolve(rc_registry_runtime(), writer, e->position, NULL, 1) == RC_REGISTRY_OK)
            c->position_resolved = 1;
    }
}

void resource_effects_recorded(ResourceCommandEffects *e,int emitted) {
    if(!e)return;
    e->emitted |= emitted != 0;
    opaque_trace_state(e,GUARD_RECORD,0,0,0);
    for(EffectClaim *c=e->claims;c;c=c->next) {
        if (c->kind == RC_REGISTRY_IMAGE && rc_trace_image_producer_range(c->effect.range)) {
            const RcRegistryWrite writer = image_ticket(c);
            rc_trace_image_producer_event(e->position, (RcRegistryImageBinding){0},
                "phase=effect opcode=%u program=%llu writer=%llu/%u resolved=%u emitted=%d "
                "effect=%#llx/%llu:%llu:%#llx+%#llx descriptor=%#llx/%llu:%llu:%#llx+%#llx pinned=%#llx",
                e->trace_opcode, (unsigned long long)e->trace_program, (unsigned long long)writer.id, writer.index,
                c->position_resolved, e->emitted,
                (unsigned long long)c->effect.address, (unsigned long long)c->effect.mapping,
                (unsigned long long)c->effect.range.backing, (unsigned long long)c->effect.range.offset,
                (unsigned long long)c->effect.range.size, (unsigned long long)c->descriptor.address,
                (unsigned long long)c->descriptor.mapping, (unsigned long long)c->descriptor.range.backing,
                (unsigned long long)c->descriptor.range.offset, (unsigned long long)c->descriptor.range.size,
                (unsigned long long)c->pinned_image);
            for (const EffectActual *a = c->actual; a; a = a->next)
                rc_trace_image_producer_event(e->position, (RcRegistryImageBinding){a->image, a->hold},
                    "phase=actual writer=%llu/%u prepared=%d recorded=%d owned=%d visible=%d "
                    "range=%#llx/%llu:%llu:%#llx+%#llx",
                    (unsigned long long)writer.id, writer.index, a->prepared, a->recorded, a->owned, a->visible,
                    (unsigned long long)a->interval.address, (unsigned long long)a->interval.mapping,
                    (unsigned long long)a->interval.range.backing, (unsigned long long)a->interval.range.offset,
                    (unsigned long long)a->interval.range.size);
        }
        if(c->kind==RC_REGISTRY_IMAGE)
            for(EffectActual *a=c->actual;a;a=a->next)if(a->recorded && a->owned &&
                !rc_registry_image_hold_covers(rc_registry_runtime(),a->hold,a->interval.range)) {
                if (rc_trace_image_producer_range(a->interval.range))
                    rc_trace_image_producer_event(e->position, (RcRegistryImageBinding){a->image, a->hold},
                        "phase=lost-hold opcode=%u program=%llu", e->trace_opcode,
                        (unsigned long long)e->trace_program);
                a->owned=0;
                invalidate_image_position(c);
            }
        if(c->kind==RC_REGISTRY_BUFFER && c->ticket.id && e->emitted) {
            if(c->descriptor.mapping) {
                EffectActual *recorded=c->actual;
                while(recorded && !recorded->recorded)recorded=recorded->next;
                if(!recorded) {
                    EffectActual *unaccounted=actual(c,0,c->effect,0);
                    if(unaccounted)unaccounted->recorded=1;
                }
            }
            // This records only the native placement of a may-write that really emitted. It remains separate
            // from exact output/write publication and lets narrow RMW consumers match prior providers.
            for(EffectActual *a=c->actual;a;a=a->next)if(a->recorded && a->native_access.allocation &&
                !a->native_access_conflict)
                (void)rc_registry_buffer_access_record(rc_registry_runtime(),c->ticket,
                    (RcRegistryBufferSpan){a->native_access_interval,a->native_access},e->position);
        }
        RcRegistryWrite image_writer=image_ticket(c);
        if(!image_writer.id || c->position_resolved)continue;
        RcRegistryImageBinding image={0};int recorded=0,known=1;
        for(EffectActual *a=c->actual;a;a=a->next)if(a->recorded) {
            recorded++;
            if(!a->owned || !a->hold.id || !rc_range_equal(a->interval.range,c->effect.range) || recorded!=1)known=0;
            image=(RcRegistryImageBinding){a->image,a->hold};
        }
        // Actual command emission without a captured destination is not cancellation. Preserve the declared
        // range through real completion; this can conservatively include an unused output of that command.
        if(!recorded && e->emitted) {
            uint32_t prepared=0;for(EffectActual *a=c->actual;a;a=a->next)prepared+=a->prepared!=0;
            rc_registry_diagnose_missing_image(rc_registry_runtime(),image_writer,e->position,prepared);
            EffectActual *a=actual(c,0,c->effect,0);
            if(a)a->recorded=1;
            recorded=1;known=0;
        }
        if(!recorded)continue;
        if (rc_trace_image_producer_range(c->effect.range))
            rc_trace_image_producer_event(e->position, image,
                "phase=effect-resolve writer=%llu/%u opcode=%u program=%llu recorded=%d known=%d",
                (unsigned long long)image_writer.id, image_writer.index, e->trace_opcode,
                (unsigned long long)e->trace_program, recorded, known);
        rc_registry_image_producer_resolve(rc_registry_runtime(),image_writer,e->position,known?&image:NULL,0);
        c->position_resolved=1;
    }
}
static void settle_normalized(ResourceCommandEffects *e,int completed,int maybe) {
    RcRegistry *r=rc_registry_runtime();
    uint32_t count=0;
    size_t range_count=0;
    for (EffectClaim *c=e->claims;c;c=c->next) if (c->descriptor.mapping && c->ticket.id) {
        count++;
        for (EffectActual *a=c->actual;a;a=a->next) if (a->recorded && !a->owned) range_count+=1+!a->visible;
    }
    if (!count) return;
    RcRegistryWrite *tickets=malloc((size_t)count*sizeof *tickets);
    if (!tickets) rt_fatal("resource effects: normalized ticket allocation failed");
    uint32_t i=0;
    for (EffectClaim *c=e->claims;c;c=c->next) if (c->descriptor.mapping && c->ticket.id) tickets[i++]=c->ticket;
    RcRegistryResult result=RC_REGISTRY_STALE;
    if (completed && rc_registry_write_submit_extents(r,tickets,count,e->position.scene)==RC_REGISTRY_OK) {
        RcRegistryWriteCompletion *completions=calloc(count,sizeof *completions);
        RcSourceRange *ranges=range_count?malloc(range_count*sizeof *ranges):NULL;
        if (completions && (!range_count || ranges)) {
            i=0;
            size_t cursor=0;
            for (EffectClaim *c=e->claims;c;c=c->next) if (c->descriptor.mapping && c->ticket.id) {
                RcRegistryWriteCompletion *completion=&completions[i++];
                completion->ticket=c->ticket;
                completion->written=ranges?ranges+cursor:NULL;
                for (EffectActual *a=c->actual;a;a=a->next) if (a->recorded && !a->owned) {
                    ranges[cursor++]=a->interval.range;
                    completion->written_count++;
                }
                completion->uncertain=ranges?ranges+cursor:NULL;
                for (EffectActual *a=c->actual;a;a=a->next) if (a->recorded && !a->owned && !a->visible) {
                    ranges[cursor++]=a->interval.range;
                    completion->uncertain_count++;
                }
            }
            result=rc_registry_write_complete_extents(r,completions,count);
        }
        free(ranges);free(completions);
    }
    if (result!=RC_REGISTRY_OK) {
        result=completed || maybe ? rc_registry_write_abandon_extents(r,tickets,count) :
                                  rc_registry_write_cancel_extents(r,tickets,count);
        if (result!=RC_REGISTRY_OK) rc_registry_fail_closed(r);
    }
    free(tickets);
}
static void settle_opaque(ResourceCommandEffects *e,int completed,int maybe) {
    RcRegistryWrite guard=e->opaque.ticket;
    if (!guard.id) return;
    RcRegistry *r=rc_registry_runtime();
    RcRegistryResult result=RC_REGISTRY_STALE;
    if (!e->emitted || (!completed && !maybe)) result=rc_registry_write_cancel(r,guard);
    else {
        if (completed && e->opaque_resolved &&
            rc_registry_write_submit_extents(r,&guard,1,e->position.scene)==RC_REGISTRY_OK)
            result=rc_registry_write_complete_extents(r,&e->opaque,1);
        if (result!=RC_REGISTRY_OK) result=rc_registry_write_guard_accumulate(r,guard);
    }
    opaque_trace_state(e,GUARD_SETTLE,completed,maybe,result);
    if (result!=RC_REGISTRY_OK) rc_registry_fail_closed(r);
}
static void dispose(ResourceCommandEffects *e,int completed,int may_have_executed) {
    const int unhanded = e->dispositions && e->dispositions->known_unhanded(e->dispositions->part);
    // The scene may have handed an earlier prefix. Only an actual part witness can cancel this body.
    if (unhanded) completed = may_have_executed = 0;
    resource_effects_recorded(e,0);
    settle_opaque(e,completed,may_have_executed);
    settle_normalized(e,completed,may_have_executed);
    EffectClaim *c=e->claims;
    while(c) {
        EffectClaim *next=c->next;
        int recorded=0;uint32_t n=0,m=0;
        for (EffectActual *a=c->actual;a;a=a->next) {
            recorded |= a->recorded;
            n += a->recorded && !a->visible && !a->owned;
            m += a->recorded && !a->owned;
        }
        if(c->shared) {
            if(!c->position_resolved)
                rc_registry_image_producer_resolve(rc_registry_runtime(),c->shared->ticket,e->position,NULL,!e->emitted && !recorded);
            for (EffectActual *a=c->actual;a;a=a->next) {
                if (!a->recorded || !a->owned) continue;
                RcRegistryImageBinding image={a->image,a->hold};
                if (completed) rc_registry_image_producer_native_completed(rc_registry_runtime(),
                    c->shared->ticket,e->position,image);
                else if (rc_registry_image_producer_projection_abandon(rc_registry_runtime(),
                            c->shared->ticket,e->position,image,may_have_executed) &&
                         may_have_executed) a->owned=0;
            }
            shared_image_release(c->shared,c->actual,completed,may_have_executed);
        }
        if (c->ticket.id && !c->descriptor.mapping) {
            if (!recorded) rc_registry_write_cancel(rc_registry_runtime(),c->ticket);
            else if (!completed) rc_registry_write_abandon(rc_registry_runtime(),c->ticket,may_have_executed);
            else if (rc_registry_write_submit(rc_registry_runtime(),c->ticket,e->position.scene)==RC_REGISTRY_OK) {
                RcSourceRange *parts=(m||n)?malloc(((size_t)m+n)*sizeof *parts):NULL;
                if ((m||n) && !parts) rt_fatal("resource effects: completion allocation failed");
                RcSourceRange *written=parts,*uncertain=parts?parts+m:NULL;
                uint32_t i=0,j=0;
                for (EffectActual *a=c->actual;a;a=a->next)if(a->recorded && !a->owned) {
                    written[i++]=a->interval.range;
                    if(!a->visible)uncertain[j++]=a->interval.range;
                }
                if(rc_registry_write_complete_effects(rc_registry_runtime(),c->ticket,written,m,uncertain,n)!=RC_REGISTRY_OK)
                    rc_registry_write_complete(rc_registry_runtime(),c->ticket,0);
                free(parts);
            } else rc_registry_write_abandon(rc_registry_runtime(),c->ticket,1);
        }
        while(c->actual) {EffectActual *a=c->actual;c->actual=a->next;if(a!=&c->inline_actual)free(a);}
        free(c);c=next;
    }
    while (e->dispositions) {
        EffectPartDisposition *disposition = e->dispositions;
        e->dispositions = disposition->next;
        disposition->release(disposition->part, disposition->owner, unhanded);
        free(disposition);
    }
    free(e->opaque_ranges);free(e);
}
static void completed(void *arg) {dispose(arg,1,0);}
static void canceled(void *arg,int may_have_executed) {dispose(arg,0,may_have_executed);}
static int claim_needs_completion(const EffectClaim *claim,RcRegistryPosition position) {
    for (const EffectActual *a=claim->actual;a;a=a->next)
        if (a->recorded && (!a->owned || (claim->shared && rc_registry_image_producer_projection_pending(
                rc_registry_runtime(),claim->shared->ticket,position,(RcRegistryImageBinding){a->image,a->hold})))) return 1;
    return 0;
}
static void cancel_normalized_idle(ResourceCommandEffects *e,uint32_t count) {
    if (!count) return;
    RcRegistryWrite local[8];
    RcRegistryWrite *tickets=count<=8?local:malloc((size_t)count*sizeof *tickets);
    if (!tickets) return; // Leaving the declarations through completion remains conservative.
    uint32_t i=0;
    for (EffectClaim *c=e->claims;c;c=c->next)
        if (c->descriptor.mapping && c->ticket.id && !claim_needs_completion(c,e->position)) tickets[i++]=c->ticket;
    if (rc_registry_write_cancel_extents(rc_registry_runtime(),tickets,count)==RC_REGISTRY_OK)
        for (EffectClaim *c=e->claims;c;c=c->next)
            if (c->descriptor.mapping && c->ticket.id && !claim_needs_completion(c,e->position)) c->ticket=(RcRegistryWrite){0};
    if (tickets!=local) free(tickets);
}
void resource_effects_release(ResourceCommandEffects *e) {
    if (!e) return;
    resource_effects_recorded(e,0);
    int recorded=e->dispositions || (e->opaque.ticket.id && e->emitted);
    int opaque_recorded=e->emitted;
    uint32_t idle=0;
    for(EffectClaim *c=e->claims;c;c=c->next) {
        int needs_completion=claim_needs_completion(c,e->position);
        opaque_recorded |= c->opaque && needs_completion;
        // An image's persistent ownership hold was installed before the recording callback marked it owned.
        // Retiring the temporary declaration now avoids keeping duplicate per-draw reservations until the fence.
        if(!needs_completion && c->ticket.id) {
            if(c->descriptor.mapping) idle++;
            else {rc_registry_write_cancel(rc_registry_runtime(),c->ticket);c->ticket=(RcRegistryWrite){0};}
        }
        recorded |= needs_completion;
    }
    if(recorded) {
        // An issued typed write can keep the command alive after its opaque path was skipped.
        if (e->opaque.ticket.id && !opaque_recorded) {
            settle_opaque(e,0,0);
            e->opaque.ticket=(RcRegistryWrite){0};
        }
        cancel_normalized_idle(e,idle);
        opaque_trace_state(e,GUARD_QUEUE,0,0,0);
        vk_completion_add_owned(e->position.scene,completed,canceled,e);
    }
    else dispose(e,0,0);
}

void resource_effects_report(uint64_t frame) {
    plat_mutex_lock(&images_lock);
    rt_log("resource command effects: frame %llu image_declarations %llu unique_image_intervals %llu; "
           "mapped declarations %llu unique %llu; CPU results transferred %llu",
        (unsigned long long)frame,(unsigned long long)image_requests,(unsigned long long)image_unique,
        (unsigned long long)mapped_image_requests,(unsigned long long)mapped_image_unique,
        (unsigned long long)__atomic_exchange_n(&cpu_results_transferred, 0, __ATOMIC_RELAXED));
    image_requests=image_unique=mapped_image_requests=mapped_image_unique=0;
    plat_mutex_unlock(&images_lock);
}
