// Ordered command reservations, adopted by actual recording instead of duplicated by late worker preparation.
#pragma once
#include "resource_core_registry.h"

typedef struct ResourceCommandEffects ResourceCommandEffects;
ResourceCommandEffects *resource_effects_create(RcRegistryPosition position);
void resource_effects_add(ResourceCommandEffects *, RcSourceRange effect, RcSourceRange descriptor,
                          RcRegistryWriterKind kind);
void resource_effects_empty(ResourceCommandEffects *, RcSourceRange descriptor);
// Unsupported semantic writers retain unknown authority only if a GPU command is actually emitted.
void resource_effects_opaque(ResourceCommandEffects *);
void resource_effects_opaque_commit(void);
int resource_effects_read_allowed(const ResourceCommandEffects *, uint64_t addr, uint64_t size);
ResourceCommandEffects *resource_effects_enter(ResourceCommandEffects *);
void resource_effects_leave(ResourceCommandEffects *previous);
// A successful guest draw/dispatch/output command was emitted in the current scope. Preparation and barriers
// alone must not call this; output coverage missing at the recording boundary remains conservatively unknown.
void resource_effects_emitted(void);
int resource_effects_buffer_prepare(uint64_t addr, uint64_t size, int cpu_visible);
void resource_effects_buffers_commit(void);
int resource_effects_image_prepare(uint64_t image, uint64_t addr, uint64_t size);
void resource_effects_image_written(uint64_t image, uint64_t addr);
void resource_effects_image_owned(uint64_t image, uint64_t addr, RcRegistryWrite hold);
// Actual operation recording has finished (after any retry), not prediction/preparation. Complete recorded image
// claims may publish their exact representation; missing/prepared-only claims remain unresolved until disposal.
// emitted is persistent evidence that this operation recorded GPU work; missing image coverage then retains the
// declared output range through completion instead of treating absent callbacks as a skipped command.
void resource_effects_recorded(ResourceCommandEffects *, int emitted);
int resource_effects_was_emitted(const ResourceCommandEffects *);
void resource_effects_release(ResourceCommandEffects *);

void resource_effects_report(uint64_t frame);
