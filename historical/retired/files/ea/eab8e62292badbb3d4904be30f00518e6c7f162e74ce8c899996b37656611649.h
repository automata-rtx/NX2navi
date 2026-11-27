#ifndef FRAME_CHAIN_H
#define FRAME_CHAIN_H

#include <stdint.h>
#include "host.h"

#define FC_KINDS(X) \
    X(APP, "app-present") X(DELIVERY, "host-delivery") \
    X(PRESENT_PREP, "present-source") X(PRESENT_HANDOFF, "present-handoff") \
    X(PRESENT_JOB, "present-job") X(COMPOSE, "composition") X(COMPOSE_LOCK, "composition-lock") \
    X(SLOT, "composition-slot-fence") X(ACQUIRE, "swapchain-acquire") X(COPY_SLOT, "display-copy-slot") \
    X(WSI_FLIP, "swapchain-flip") X(WSI_CALL, "queue-present") X(COMPOSE_SUBMIT, "composition-submit") \
    X(WSI_COPY, "display-copy-submit") X(PACING, "present-pacing") \
    X(COMPLETION, "completion-results") X(COMPLETION_WAIT, "completion-gpu-wait") \
    X(COMPLETION_CALLBACKS, "completion-callbacks") X(COMPLETION_COLLECT, "completion-collect") \
    X(GPU, "graphics-timestamps") X(GPU_MIRROR, "mirror-timestamps") \
    X(GPU_UNCALIBRATED, "graphics-timestamps-uncalibrated") X(SUBMIT_CALL, "queue-submit") \
    X(FENCE_EXEC, "executed-timeline-wait") X(FENCE_DONE, "completion-timeline-wait")

#define FC_ENUM(name, label) FC_##name,
enum { FC_KINDS(FC_ENUM) FC_PERF_BASE = 64, FC_RP_BASE = 128 };
#undef FC_ENUM

extern int frame_chain_on;
void frame_chain_note(unsigned kind, uint64_t start, uint64_t end, uint64_t detail, uint32_t tid);
void frame_chain_span(unsigned kind, uint64_t start, uint64_t end, uint64_t detail);

typedef struct { uint64_t start, detail; unsigned kind; } FrameChainScope;

static inline FrameChainScope frame_chain_begin(unsigned kind, uint64_t detail) {
    return (FrameChainScope){frame_chain_on ? kern_now_ns() : 0, detail, kind};
}

static inline void frame_chain_end(FrameChainScope *scope) {
    if (!scope->start) return;
    frame_chain_span(scope->kind, scope->start, kern_now_ns(), scope->detail);
    scope->start = 0;
}

#define FC_SCOPE(name, kind, detail) \
    FrameChainScope name __attribute__((cleanup(frame_chain_end))) = frame_chain_begin(kind, detail)
#define FC_END(name) frame_chain_end(&(name))
#define FC_CALL(kind, detail, expression) ({ FC_SCOPE(_fc_scope, kind, detail); (expression); })

#endif
