#include "resource_image_write.h"
#include "resource_core_registry.h"
#include "resource_command_effects.h"
#include "host.h"
#include "nvn_api.h"
#include "vk.h"
#include <stdlib.h>

struct ResourceImageWrite {
    ResourceImageWrite *next;
    uint64_t image, addr, size, fence;
    RcRegistryWrite ticket;
    int recorded, owned;
};
static __thread ResourceImageScope *image_scope;

void resource_image_scope_begin(ResourceImageScope *scope, uint64_t fence) {
    if (!scope || scope->active) rt_fatal("resource image: invalid scope begin");
    *scope = (ResourceImageScope){.parent = image_scope, .fence = fence, .active = 1};
    image_scope = scope;
}

void resource_image_prepare(uint64_t image, uint64_t addr, uint64_t size) {
    // Resource look-ahead outside a recording scope does not acquire writable execution authority.
    if (!image_scope || !image || !size) return;
    // Ordered declarations still need the actual destination of GPU-only output. Otherwise an emitted command
    // with a conservative declaration retains that whole declaration instead of its precise destination. Scope
    // allocation is deduplicated separately from each command's effect notification. A GPU-only scope record
    // carries no CPU reservation, but still guards notifications against consuming an outer scope's preparation.
    int declared = resource_effects_image_prepare(image, addr, size);
    for (ResourceImageWrite *w = image_scope->writes; w; w = w->next)
        if (w->image == image && w->addr == addr && w->size == size) return;
    ResourceImageWrite *w = calloc(1, sizeof *w);
    if (!w) rt_fatal("resource image: write reservation allocation failed");
    w->image = image; w->addr = addr; w->size = size; w->fence = image_scope->fence;
    if (!declared && !nvn_gpu_only(addr))
        rc_registry_write_begin(rc_registry_runtime(), (RcSourceRange){1, addr, size}, RC_REGISTRY_IMAGE, &w->ticket);
    w->next = image_scope->writes;
    image_scope->writes = w;
}

void resource_image_written(uint64_t image, uint64_t addr) {
    // Search the nearest scope only. A nested helper cannot consume a reservation belonging to its caller.
    if (!image_scope) return;
    for (ResourceImageWrite *w = image_scope->writes; w; w = w->next)
        if (w->image == image && w->addr == addr) {
            w->recorded = 1;w->owned = 0;resource_effects_image_written(image,addr);
        }
}

void resource_image_owned(uint64_t image, uint64_t addr, RcRegistryWrite hold) {
    if (!image_scope) return;
    for (ResourceImageWrite *w = image_scope->writes; w; w = w->next)
        if (w->recorded && w->image == image && w->addr == addr) {
            w->owned = 1;resource_effects_image_owned(image,addr,hold);
        }
}

static void image_write_completed(void *arg) {
    ResourceImageWrite *w = arg;
    if (w->ticket.id) {
        rc_registry_write_submit(rc_registry_runtime(), w->ticket, w->fence);
        // The image may no longer have a legacy Tex association. The range obligation survives that retirement;
        // only real readback/replacement may restore CPU authority.
        rc_registry_write_complete(rc_registry_runtime(), w->ticket, 0);
    }
    free(w);
}

static void image_write_canceled(void *arg, int may_have_executed) {
    ResourceImageWrite *w = arg;
    if (w->ticket.id) rc_registry_write_abandon(rc_registry_runtime(), w->ticket, may_have_executed);
    free(w);
}

void resource_image_scope_end(ResourceImageScope *scope) {
    if (!scope || !scope->active) return;
    if (image_scope != scope) rt_fatal("resource image: scopes must end in nesting order");
    image_scope = scope->parent;
    scope->active = 0;
    ResourceImageWrite *w = scope->writes;
    scope->writes = NULL;
    while (w) {
        ResourceImageWrite *next = w->next;
        if (!w->recorded || w->owned) {
            if (w->ticket.id) rc_registry_write_cancel(rc_registry_runtime(), w->ticket);
            free(w);
        } else {
            if (!w->fence) rt_fatal("resource image: recorded write has no completion fence");
            vk_completion_add_owned(w->fence, image_write_completed, image_write_canceled, w);
        }
        w = next;
    }
}
