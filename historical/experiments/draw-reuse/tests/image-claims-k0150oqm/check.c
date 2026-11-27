
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "resource_command_effects.h"

static RcRegistry *registry;
#define rc_registry_runtime() registry
typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
static void plat_mutex_lock(PlatMutex *p) { assert(!*p); *p = 1; }
static void plat_mutex_unlock(PlatMutex *p) { assert(*p); *p = 0; }
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
typedef struct EffectBufferPreservation {
    struct EffectBufferPreservation *next;
    void *receipt;
    ResourceBufferPreserveCheck check;
    void (*release)(void *);
} EffectBufferPreservation;
typedef struct EffectActual {
    struct EffectActual *next;
    RcInterval interval;
    uint64_t image;
    RcRegistryWrite hold;
    int prepared, recorded, visible, owned;
    RcRegistryBufferLocation native_buffer;
    int native_buffer_conflict;
    RcRegistryBufferLocation preserved_location;
    EffectBufferPreservation *preservation;
    int preservation_conflict;
    RcRegistryBufferLocation native_access;
    RcInterval native_access_interval;
    int native_access_conflict;
    ResourceRawReadback raw_readback;
    unsigned image_readback;
} EffectActual;
typedef struct SharedImageClaim {
    struct SharedImageClaim *next;
    RcInterval interval;
    uint64_t scene;
    RcRegistryWrite ticket;
    uint32_t refs, count, capacity;
    RcRegistryImageEffectSpan *spans;
    int executed, broad;
} SharedImageClaim;
enum { SHARED_IMAGE_BUCKETS = 1024 };
static SharedImageClaim *shared_images[SHARED_IMAGE_BUCKETS];
static PlatMutex images_lock=PLAT_MUTEX_INIT;
static uint64_t image_requests,image_unique,mapped_image_requests,mapped_image_unique;
static uint64_t cpu_results_transferred;

int vk_regular_buffer_trace(void);

static SharedImageClaim *shared_image_find(SharedImageClaim *p,RcInterval interval,uint64_t scene) {
    for(;p;p=p->next)
        if(p->scene==scene && p->interval.address==interval.address && p->interval.mapping==interval.mapping &&
           rc_range_equal(p->interval.range,interval.range)) return p;
    return NULL;
}

// A claim is shared only by exactly equal intervals in one scene. Individual producer positions
// remain in the registry, even when thousands of operations share one interval.
static SharedImageClaim **shared_image_bucket(RcInterval interval, uint64_t scene) {
    uint64_t key = (interval.address >> 6) ^ (interval.range.offset >> 12) ^
        (interval.mapping * UINT64_C(0x9e3779b97f4a7c15)) ^ interval.range.backing ^
        interval.range.size ^ scene;
    key = (key ^ (key >> 32)) * UINT64_C(0xbf58476d1ce4e5b9);
    return &shared_images[key >> (64 - 10)];
}

static SharedImageClaim *shared_image_take(RcSourceRange range,RcRegistryPosition position) {
    plat_mutex_lock(&images_lock);image_requests++;
    RcInterval interval={.address=range.offset,.range=range};
    SharedImageClaim **bucket=shared_image_bucket(interval,position.scene);
    SharedImageClaim *p=shared_image_find(*bucket,interval,position.scene);
    if(p) {
        if(p->ticket.id)rc_registry_image_producer_add(rc_registry_runtime(),p->ticket,position);
        p->refs++;plat_mutex_unlock(&images_lock);return p;
    }
    p=calloc(1,sizeof *p);
    if(!p)rt_fatal("resource effects: shared image allocation failed");
    p->interval=interval;p->scene=position.scene;p->refs=1;image_unique++;
    rc_registry_write_begin_at(rc_registry_runtime(),range,RC_REGISTRY_IMAGE,position,&p->ticket);
    if(p->ticket.id)rc_registry_image_producer_add(rc_registry_runtime(),p->ticket,position);
    p->next=*bucket;*bucket=p;plat_mutex_unlock(&images_lock);return p;
}
static void shared_image_note(RcRegistryPosition *first, RcRegistryPosition *last, RcRegistryPosition output) {
    if (!rc_registry_position_valid(*first) || rc_registry_position_compare(output, *first) < 0) *first = output;
    if (rc_registry_position_compare(output, *last) > 0) *last = output;
}

static int shared_image_part(SharedImageClaim *claim, RcSourceRange range, RcRegistryPosition output, int completed) {
    uint32_t i = 0;
    while (i < claim->count && !rc_range_equal(claim->spans[i].range, range)) ++i;
    if (i == claim->count) {
        if (i == claim->capacity) {
            if (claim->capacity > UINT32_MAX / 2) return 0;
            uint32_t capacity = claim->capacity ? claim->capacity * 2 : 4;
            RcRegistryImageEffectSpan *spans = realloc(claim->spans, (size_t)capacity * sizeof *spans);
            if (!spans) return 0;
            claim->spans = spans;
            claim->capacity = capacity;
        }
        claim->spans[claim->count++] = (RcRegistryImageEffectSpan){.range = range};
    }
    RcRegistryImageEffectSpan *span = &claim->spans[i];
    shared_image_note(&span->first, &span->latest, output);
    if (completed) shared_image_note(&span->completed_first, &span->completed_latest, output);
    return 1;
}

static void shared_image_release(SharedImageClaim *p, EffectActual *actuals, RcRegistryPosition output,
                                 int completed, int maybe) {
    plat_mutex_lock(&images_lock);
    RcRegistry *r = rc_registry_runtime();
    int unowned = 0, owned = 0;
    for (EffectActual *a = actuals; a; a = a->next) {
        if (!a->recorded) continue;
        if (a->owned) { owned = 1; continue; }
        unowned = 1;
        if (completed || maybe) {
            p->executed = 1;
            if (!p->broad && (a->visible || !shared_image_part(p, a->interval.range, output, completed)))
                p->broad = 1;
        }
    }
    if (unowned && p->ticket.id) {
        if ((owned && (completed || maybe)) ||
            rc_registry_image_producer_settle(r, p->ticket, output, completed || maybe) != RC_REGISTRY_OK)
            p->broad = 1;
    }

    if (--p->refs) { plat_mutex_unlock(&images_lock); return; }
    SharedImageClaim **at = shared_image_bucket(p->interval, p->scene);
    while (*at && *at != p) at = &(*at)->next;
    if (*at != p) rt_fatal("resource effects: shared image ownership lost");
    *at = p->next;
    if (p->ticket.id) {
        if (!p->executed) rc_registry_write_cancel(r, p->ticket);
        else if (p->broad || rc_registry_image_effects_settle(r, p->ticket, p->spans, p->count) != RC_REGISTRY_OK)
            rc_registry_write_abandon(r, p->ticket, 1);
    }
    free(p->spans);
    free(p);
    plat_mutex_unlock(&images_lock);
}
typedef struct EffectClaim {
    struct EffectClaim *next;
    RcInterval effect, descriptor;
    RcRegistryWriterKind kind;
    uint64_t pinned_image;
    ResourceImageEffectRole *role;
    int opaque;
    RcRegistryWrite ticket;
    SharedImageClaim *shared;
    EffectActual *actual;
    EffectActual inline_actual;
    uint8_t inline_used, position_resolved;
} EffectClaim;
static RcRegistryResult shared_image_take_mapped(EffectClaim *claims,RcRegistryWriteExtent *extents,
                                                RcRegistryWrite *tickets,RcRegistryPosition position) {
    SharedImageClaim *pending=NULL;
    uint32_t missing=0;
    RcRegistryResult result=RC_REGISTRY_OK;
    plat_mutex_lock(&images_lock);
    for (EffectClaim *c=claims;c;c=c->next) {
        SharedImageClaim **bucket=shared_image_bucket(c->effect,position.scene);
        SharedImageClaim *p=shared_image_find(*bucket,c->effect,position.scene);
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
            SharedImageClaim **bucket=shared_image_bucket(p->interval,p->scene);
            p->next=*bucket;
            *bucket=p;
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


static SharedImageClaim *take_mapped(RcInterval interval, RcRegistryPosition position) {
    EffectClaim claim = {.effect = interval};
    RcRegistryWriteExtent extent;
    RcRegistryWrite ticket;
    assert(shared_image_take_mapped(&claim, &extent, &ticket, position) == RC_REGISTRY_OK);
    return claim.shared;
}

static void cancel_claim(SharedImageClaim *claim, RcRegistryPosition output) {
    assert(rc_registry_image_producer_resolve(registry, claim->ticket, output, NULL, 1) == RC_REGISTRY_OK);
    shared_image_release(claim, NULL, output, 0, 0);
}

static uint32_t unresolved(RcRegistryWrite ticket, RcRegistryPosition output) {
    RcRegistryImageProducerState state;
    assert(rc_registry_image_producer_state(registry, ticket, output, &state));
    return state.unresolved;
}

int main(void) {
    registry = rc_registry_create((RcRegistryConfig){256, 128, 16});
    assert(registry);
    const RcRegistryPosition early = {1, 3}, later = {1, 5}, next_scene = {2, 3};
    const RcInterval a = {0x1000, 11, {2, 0x1000, 64}};
    RcInterval b = a;
    do {
        b.address += 64;
        b.range.offset += 64;
    } while (shared_image_bucket(a, early.scene) != shared_image_bucket(b, early.scene));
    RcInterval remapped = a;
    remapped.mapping++;

    assert(rc_registry_declare_through(registry, (RcRegistryPosition){1, 2}) == RC_REGISTRY_OK);
    EffectClaim duplicate = {.effect = a}, first = {.next = &duplicate, .effect = a};
    RcRegistryWriteExtent extents[2];
    RcRegistryWrite tickets[2];
    assert(shared_image_take_mapped(&first, extents, tickets, early) == RC_REGISTRY_OK);
    assert(first.shared == duplicate.shared && first.shared->refs == 2);
    SharedImageClaim *collision = take_mapped(b, early);
    SharedImageClaim *mapped_elsewhere = take_mapped(remapped, early);
    assert(first.shared != collision && first.shared != mapped_elsewhere && collision != mapped_elsewhere);
    assert(unresolved(first.shared->ticket, early) == 2);
    assert(rc_registry_declare_through(registry, (RcRegistryPosition){1, 4}) == RC_REGISTRY_OK);

    SharedImageClaim *delayed = take_mapped(a, later);
    assert(delayed == first.shared && delayed->refs == 3);
    assert(unresolved(delayed->ticket, later) == 1);
    cancel_claim(first.shared, early);
    assert(unresolved(delayed->ticket, early) == 1 && unresolved(delayed->ticket, later) == 1);
    cancel_claim(duplicate.shared, early);
    assert(unresolved(delayed->ticket, early) == 0 && unresolved(delayed->ticket, later) == 1);

    assert(rc_registry_declare_through(registry, (RcRegistryPosition){2, 2}) == RC_REGISTRY_OK);
    SharedImageClaim *new_scene = take_mapped(a, next_scene);
    assert(new_scene != delayed && new_scene->ticket.id != delayed->ticket.id);
    cancel_claim(collision, early);
    assert(shared_image_find(*shared_image_bucket(a, early.scene), a, early.scene) == delayed);
    cancel_claim(mapped_elsewhere, early);
    cancel_claim(new_scene, next_scene);
    cancel_claim(delayed, later);

    const RcSourceRange legacy = {RC_GUEST_COMPATIBILITY_BACKING, 0x5000, 64};
    const RcRegistryPosition legacy_output = {2, 5};
    SharedImageClaim *legacy_a = shared_image_take(legacy, legacy_output);
    SharedImageClaim *legacy_b = shared_image_take(legacy, legacy_output);
    assert(legacy_a == legacy_b && unresolved(legacy_a->ticket, legacy_output) == 2);
    cancel_claim(legacy_a, legacy_output);
    cancel_claim(legacy_b, legacy_output);

    for (unsigned i = 0; i < SHARED_IMAGE_BUCKETS; ++i) assert(!shared_images[i]);
    assert(!rc_registry_stats(registry).writers);
    rc_registry_destroy(registry);
    puts("Shared image claims preserve colliding keys, mapping and scene identities, and each producer position.");
    (void)cpu_results_transferred;
}
