
#include <assert.h>
#include <stdio.h>
#define RC_REGISTRY_SINGLE_THREADED 1
#define rc_registry_runtime unused_registry_runtime
#include "resource_core_registry.c"
#undef rc_registry_runtime
#define RWT_REGION(where, region) ((void)0)
typedef struct { uint64_t fence, resource_op; } VkExec;
static VkExec *x_cur;
static RcRegistry *registry;
static RcRegistry *rc_registry_runtime(void) { return registry; }
static uint64_t mem_mapping_serial(void) { return 3; }
static uint64_t mem_protection_serial(void) { return 4; }
static uint32_t vk_texture_slots_gen(void) { return 5; }
static uint32_t vk_texture_epoch(void) { return 6; }
static uint32_t vk_sampler_gen(void) { return 7; }
static uint32_t vk_pool_kinds_used = 1u << 2;

static struct {uint64_t scene,ordinal,next_scene,next_ordinal,authority,legacy_authority,mapping,protection;uint32_t slots,epoch,samplers,kinds;} pool_order;
RcRegistryPosition vk_exec_resource_position(void) {
    return x_cur && x_cur->resource_op ?
        (RcRegistryPosition){x_cur->fence, x_cur->resource_op * 2} : (RcRegistryPosition){0};
}

static int pool_order_current(void) {
    RWT_REGION(work_order, RWT_REGION_POOL_ORDER);
    RcRegistryPosition p=vk_exec_resource_position();
    RcRegistryPosition origin={__atomic_load_n(&pool_order.scene,__ATOMIC_ACQUIRE),__atomic_load_n(&pool_order.ordinal,__ATOMIC_ACQUIRE)};
    RcRegistryPosition next={__atomic_load_n(&pool_order.next_scene,__ATOMIC_ACQUIRE),__atomic_load_n(&pool_order.next_ordinal,__ATOMIC_ACQUIRE)};
    uint64_t authority=rc_registry_authority_epoch(rc_registry_runtime());
    uint64_t legacy=__atomic_load_n(&pool_order.legacy_authority,__ATOMIC_ACQUIRE);
    return p.scene && p.scene==origin.scene && rc_registry_position_compare(p,origin)>=0 &&
        (!next.scene || rc_registry_position_compare(p,next)<0) && authority &&
        authority==__atomic_load_n(&pool_order.authority,__ATOMIC_ACQUIRE) &&
        (!legacy || legacy==rc_registry_authority_epoch(rc_registry_runtime())) &&
        mem_mapping_serial()==__atomic_load_n(&pool_order.mapping,__ATOMIC_ACQUIRE) &&
        mem_protection_serial()==__atomic_load_n(&pool_order.protection,__ATOMIC_ACQUIRE) &&
        vk_texture_slots_gen()==__atomic_load_n(&pool_order.slots,__ATOMIC_ACQUIRE) &&
        vk_texture_epoch()==__atomic_load_n(&pool_order.epoch,__ATOMIC_ACQUIRE) &&
        vk_sampler_gen()==__atomic_load_n(&pool_order.samplers,__ATOMIC_ACQUIRE) &&
        __atomic_load_n(&vk_pool_kinds_used,__ATOMIC_RELAXED)==__atomic_load_n(&pool_order.kinds,__ATOMIC_ACQUIRE) &&
        rc_registry_position_open(rc_registry_runtime(),p) &&
        authority==rc_registry_authority_epoch(rc_registry_runtime());
}


int main(void) {
    registry = rc_registry_create((RcRegistryConfig){16, 16, 8});
    assert(registry);
    VkExec ex = {.fence=9, .resource_op=7};
    x_cur = &ex;
    RcRegistryPosition read = vk_exec_resource_position();
    assert(read.scene == 9 && read.ordinal == 14);
    assert(rc_registry_declare_through(registry,read) == RC_REGISTRY_OK);
    pool_order = (__typeof__(pool_order)){
        .scene=read.scene, .ordinal=read.ordinal, .authority=rc_registry_authority_epoch(registry),
        .mapping=3, .protection=4, .slots=5, .epoch=6, .samplers=7, .kinds=vk_pool_kinds_used,
    };
    assert(pool_order_current());
    ex.resource_op = 0; // Ordered input preparation returns here before validating the same planned dispatch.
    assert(!pool_order_current());
    ex.resource_op = 7;
    assert(pool_order_current());

    const RcSourceRange sampled = {1, 0x1000, 0x100};
    uint64_t ordered = rc_registry_ordered_epoch(registry);
    RcRegistryWrite future;
    RcRegistryPosition output = {read.scene, read.ordinal+1};
    assert(rc_registry_write_begin_at(registry,(RcSourceRange){1,0x4000,0x100},RC_REGISTRY_IMAGE,output,&future) == RC_REGISTRY_OK);
    assert(rc_registry_declare_through(registry,output) == RC_REGISTRY_OK);
    assert(rc_registry_ordered_epoch(registry) == ordered);
    assert(rc_registry_authority_epoch(registry) != pool_order.authority);
    assert(rc_registry_read_range_at(registry,sampled,read) == RC_REGISTRY_OK);
    assert(!pool_order_current()); // A finite pool recheck after declaring this later output would reject it.
    assert(rc_registry_write_cancel(registry,future) == RC_REGISTRY_OK);
    rc_registry_destroy(registry);
    puts("recording ordinal and future output declaration reproduced distinct prepared pool refusals");
}
