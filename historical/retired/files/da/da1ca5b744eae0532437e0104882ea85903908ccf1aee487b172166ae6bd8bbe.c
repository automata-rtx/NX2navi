#include "resource_command_effects.h"
#include "host.h"
#include "vk.h"
#include <stdlib.h>
#include "platform/platform.h"

typedef struct EffectActual {
    struct EffectActual *next;
    RcSourceRange range;
    uint64_t image;
    RcRegistryWrite hold;
    int prepared, recorded, visible, owned;
} EffectActual;
typedef struct SharedImageClaim {
    struct SharedImageClaim *next;
    RcSourceRange range;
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
static uint64_t image_requests,image_unique;
static SharedImageClaim *shared_image_take(RcSourceRange range,RcRegistryPosition position) {
    plat_mutex_lock(&images_lock);image_requests++;
    for(SharedImageClaim *p=shared_images;p;p=p->next)
        if(p->scene==position.scene && p->range.backing==range.backing && p->range.offset==range.offset && p->range.size==range.size) {
            if(p->ticket.id)rc_registry_image_producer_add(rc_registry_runtime(),p->ticket,position);
            p->refs++;plat_mutex_unlock(&images_lock);return p;
        }
    SharedImageClaim *p=calloc(1,sizeof *p);
    if(!p)rt_fatal("resource effects: shared image allocation failed");
    p->range=range;p->scene=position.scene;p->refs=1;image_unique++;
    rc_registry_write_begin_at(rc_registry_runtime(),range,RC_REGISTRY_IMAGE,position,&p->ticket);
    if(p->ticket.id)rc_registry_image_producer_add(rc_registry_runtime(),p->ticket,position);
    p->next=shared_images;shared_images=p;plat_mutex_unlock(&images_lock);return p;
}
static void shared_image_part(RcSourceRange **parts,uint32_t *count,uint32_t *capacity,RcSourceRange range) {
    uint64_t lo=range.offset,hi=lo+range.size;
    for(uint32_t i=0;i<*count;) {
        RcSourceRange r=(*parts)[i];uint64_t end=r.offset+r.size;
        if(end<lo || hi<r.offset){i++;continue;}
        if(r.offset<lo)lo=r.offset;if(end>hi)hi=end;
        (*parts)[i]=(*parts)[--*count];i=0;
    }
    if(*count==*capacity) {
        uint32_t n=*capacity?*capacity*2:4;
        void *v=realloc(*parts,(size_t)n*sizeof **parts);
        if(!v)rt_fatal("resource effects: shared image parts allocation failed");
        *parts=v;*capacity=n;
    }
    (*parts)[(*count)++]=(RcSourceRange){1,lo,hi-lo};
}
static void shared_image_release(SharedImageClaim *p,EffectActual *actuals,int completed,int maybe) {
    plat_mutex_lock(&images_lock);
    for(EffectActual *a=actuals;a;a=a->next) if(a->recorded && !a->owned && (completed || maybe)) {
        p->executed=1;p->abandoned|=!completed;
        if(completed) {
            shared_image_part(&p->written,&p->written_count,&p->written_capacity,a->range);
            if(!a->visible)shared_image_part(&p->uncertain,&p->count,&p->capacity,a->range);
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
    RcSourceRange effect, descriptor;
    RcRegistryWriterKind kind;
    int opaque;
    RcRegistryWrite ticket;
    SharedImageClaim *shared;
    EffectActual *actual;
    EffectActual inline_actual;
    uint8_t inline_used, position_resolved;
} EffectClaim;
struct ResourceCommandEffects {
    RcRegistryPosition position;
    EffectClaim *claims;
    int emitted;
};
static _Thread_local ResourceCommandEffects *current;
static int contains(RcSourceRange outer, uint64_t addr, uint64_t size) {
    return size && size <= UINT64_MAX-addr && addr >= outer.offset &&
        addr+size <= outer.offset+outer.size;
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
    c->effect=effect;c->descriptor=descriptor;c->kind=kind;
    if (effect.size) {
        if(kind==RC_REGISTRY_IMAGE)c->shared=shared_image_take(effect,e->position);
        else rc_registry_write_begin_at(rc_registry_runtime(),effect,kind,e->position,&c->ticket);
    }
    c->next=e->claims;e->claims=c;
}
void resource_effects_empty(ResourceCommandEffects *e,RcSourceRange descriptor) {
    resource_effects_add(e,(RcSourceRange){0},descriptor,RC_REGISTRY_BUFFER);
}
void resource_effects_opaque(ResourceCommandEffects *e) {
    for(EffectClaim *c=e->claims;c;c=c->next)if(c->opaque)return;
    RcSourceRange domain={1,0,UINT64_MAX};
    resource_effects_add(e,domain,domain,RC_REGISTRY_UNKNOWN);e->claims->opaque=1;
}
int resource_effects_read_allowed(const ResourceCommandEffects *e,uint64_t addr,uint64_t size) {
    if (!size || size>UINT64_MAX-addr) return 0;
    for (EffectClaim *c=e?e->claims:NULL;c;c=c->next)
        if(c->effect.size && addr<c->effect.offset+c->effect.size && c->effect.offset<addr+size) return 0;
    return 1;
}
ResourceCommandEffects *resource_effects_enter(ResourceCommandEffects *e) {
    ResourceCommandEffects *old=current;current=e;return old;
}
void resource_effects_leave(ResourceCommandEffects *previous) {current=previous;}
void resource_effects_emitted(void) {if(current)current->emitted=1;}
static EffectActual *actual(EffectClaim *c,uint64_t image,uint64_t addr,uint64_t size,int visible) {
    uint64_t lo=addr>c->effect.offset?addr:c->effect.offset;
    uint64_t hi=addr+size<c->effect.offset+c->effect.size?addr+size:c->effect.offset+c->effect.size;
    if (hi<=lo) return NULL;
    if(c->position_resolved && c->shared)
        rc_registry_image_producer_invalidate(rc_registry_runtime(),c->shared->ticket);
    for (EffectActual *a=c->actual;a;a=a->next)
        if (a->image==image && a->range.offset==lo && a->range.size==hi-lo) {
            a->visible &= visible;a->prepared=1;return a;
        }
    EffectActual *a=c->inline_used?calloc(1,sizeof *a):&c->inline_actual;
    if (!a) rt_fatal("resource effects: actual range allocation failed");
    c->inline_used=1;
    a->image=image;a->range=(RcSourceRange){1,lo,hi-lo};a->visible=visible;a->prepared=1;
    a->next=c->actual;c->actual=a;return a;
}
void resource_effects_opaque_commit(void) {
    for(EffectClaim *c=current?current->claims:NULL;c;c=c->next)if(c->opaque) {
        EffectActual *a=actual(c,0,0,UINT64_MAX,0);if(a)a->recorded=1;
    }
}
int resource_effects_buffer_prepare(uint64_t addr,uint64_t size,int visible) {
    int covered=0;
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_BUFFER && contains(c->descriptor,addr,size)) {
            covered=1;actual(c,0,addr,size,visible);
        }
    return covered;
}
void resource_effects_buffers_commit(void) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_BUFFER)
            for (EffectActual *a=c->actual;a;a=a->next) if (a->prepared) a->recorded=1;
}
int resource_effects_image_prepare(uint64_t image,uint64_t addr,uint64_t size) {
    int covered=0;
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_IMAGE && contains(c->descriptor,addr,size)) {
            covered=1;actual(c,image,addr,size,0);
        }
    return covered;
}
void resource_effects_image_written(uint64_t image,uint64_t addr) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_IMAGE)
            for (EffectActual *a=c->actual;a;a=a->next)
                if (a->image==image && addr<=a->range.offset) {
                    a->recorded=1;a->owned=0;
                    if(c->position_resolved && c->shared)
                        rc_registry_image_producer_invalidate(rc_registry_runtime(),c->shared->ticket);
                }
}
void resource_effects_image_owned(uint64_t image,uint64_t addr,RcRegistryWrite hold) {
    for (EffectClaim *c=current?current->claims:NULL;c;c=c->next)
        if (c->kind==RC_REGISTRY_IMAGE)
            for (EffectActual *a=c->actual;a;a=a->next)
                if (a->image==image && addr<=a->range.offset && a->recorded) {
                    a->owned=1;a->hold=hold;
                    if(c->position_resolved && c->shared)
                        rc_registry_image_producer_invalidate(rc_registry_runtime(),c->shared->ticket);
                }
}
void resource_effects_recorded(ResourceCommandEffects *e,int emitted) {
    if(!e)return;
    e->emitted |= emitted != 0;
    for(EffectClaim *c=e->claims;c;c=c->next) {
        for(EffectActual *a=c->actual;a;a=a->next)if(a->recorded && a->owned &&
            !rc_registry_image_hold_covers(rc_registry_runtime(),a->hold,a->range)) {
            a->owned=0;
            if(c->position_resolved && c->shared)
                rc_registry_image_producer_invalidate(rc_registry_runtime(),c->shared->ticket);
        }
        if(!c->shared || c->position_resolved)continue;
        RcRegistryImageBinding image={0};int recorded=0,known=1;
        for(EffectActual *a=c->actual;a;a=a->next)if(a->recorded) {
            recorded++;
            if(!a->owned || !a->hold.id || !rc_range_equal(a->range,c->effect) || recorded!=1)known=0;
            image=(RcRegistryImageBinding){a->image,a->hold};
        }
        // Actual command emission without a captured destination is not cancellation. Preserve the declared
        // range through real completion; this can conservatively include an unused output of that command.
        if(!recorded && e->emitted) {
            uint32_t prepared=0;for(EffectActual *a=c->actual;a;a=a->next)prepared+=a->prepared!=0;
            rc_registry_diagnose_missing_image(rc_registry_runtime(),c->shared->ticket,e->position,prepared);
            EffectActual *a=actual(c,0,c->effect.offset,c->effect.size,0);
            if(a)a->recorded=1;
            recorded=1;known=0;
        }
        if(!recorded)continue;
        rc_registry_image_producer_resolve(rc_registry_runtime(),c->shared->ticket,e->position,known?&image:NULL,0);
        c->position_resolved=1;
    }
}
int resource_effects_was_emitted(const ResourceCommandEffects *e) {
    return e && e->emitted;
}
static void dispose(ResourceCommandEffects *e,int completed,int may_have_executed) {
    resource_effects_recorded(e,0);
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
            shared_image_release(c->shared,c->actual,completed,may_have_executed);
        }
        if (c->ticket.id) {
            if (!recorded) rc_registry_write_cancel(rc_registry_runtime(),c->ticket);
            else if (!completed) rc_registry_write_abandon(rc_registry_runtime(),c->ticket,may_have_executed);
            else if (rc_registry_write_submit(rc_registry_runtime(),c->ticket,e->position.scene)==RC_REGISTRY_OK) {
                RcSourceRange *parts=(m||n)?malloc(((size_t)m+n)*sizeof *parts):NULL;
                if ((m||n) && !parts) rt_fatal("resource effects: completion allocation failed");
                RcSourceRange *written=parts,*uncertain=parts?parts+m:NULL;
                uint32_t i=0,j=0;
                for (EffectActual *a=c->actual;a;a=a->next)if(a->recorded && !a->owned) {
                    written[i++]=a->range;
                    if(!a->visible)uncertain[j++]=a->range;
                }
                if(rc_registry_write_complete_effects(rc_registry_runtime(),c->ticket,written,m,uncertain,n)!=RC_REGISTRY_OK)
                    rc_registry_write_complete(rc_registry_runtime(),c->ticket,0);
                free(parts);
            } else rc_registry_write_abandon(rc_registry_runtime(),c->ticket,1);
        }
        while(c->actual) {EffectActual *a=c->actual;c->actual=a->next;if(a!=&c->inline_actual)free(a);}
        free(c);c=next;
    }
    free(e);
}
static void completed(void *arg) {dispose(arg,1,0);}
static void canceled(void *arg,int may_have_executed) {dispose(arg,0,may_have_executed);}
void resource_effects_release(ResourceCommandEffects *e) {
    if (!e) return;
    resource_effects_recorded(e,0);
    int recorded=0;
    for(EffectClaim *c=e->claims;c;c=c->next) {
        int needs_completion=0;
        for(EffectActual *a=c->actual;a;a=a->next) needs_completion |= a->recorded && !a->owned;
        // An image's persistent ownership hold was installed before the recording callback marked it owned.
        // Retiring the temporary declaration now avoids keeping duplicate per-draw reservations until the fence.
        if(!needs_completion && c->ticket.id) {
            rc_registry_write_cancel(rc_registry_runtime(),c->ticket);c->ticket=(RcRegistryWrite){0};
        }
        recorded |= needs_completion;
    }
    if(recorded) vk_completion_add_owned(e->position.scene,completed,canceled,e);
    else dispose(e,0,0);
}

void resource_effects_report(uint64_t frame) {
    plat_mutex_lock(&images_lock);
    rt_log("resource command effects: frame %llu image_declarations %llu unique_image_intervals %llu",
        (unsigned long long)frame,(unsigned long long)image_requests,(unsigned long long)image_unique);
    image_requests=image_unique=0;plat_mutex_unlock(&images_lock);
}
