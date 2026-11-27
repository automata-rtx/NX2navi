// Ordered command reservations, adopted by actual recording instead of duplicated by late worker preparation.
#pragma once
#include "resource_core_registry.h"

typedef struct ResourceCommandEffects ResourceCommandEffects;
ResourceCommandEffects *resource_effects_create(RcRegistryPosition position);
void resource_effects_add(ResourceCommandEffects *, RcSourceRange effect, RcSourceRange descriptor,
                          RcRegistryWriterKind kind);
void resource_effects_empty(ResourceCommandEffects *, RcSourceRange descriptor);
// Stable backing/mapping intervals captured at declaration. Empty effect coverage declares complete no-write
// descriptor coverage. An unsuccessful declaration confers no permission to issue the operation.
// The exact native buffer descriptors enter the ordinary effect ledger and expose its own writer tickets.
RcRegistryResult resource_effects_add_buffer_phase(ResourceCommandEffects *, const RcInterval *, uint32_t,
                                                  RcRegistryBufferPhaseExtent *);
RcRegistryResult resource_effects_add_intervals(ResourceCommandEffects *, const RcInterval *effects, uint32_t effect_count,
                                                const RcInterval *descriptors, uint32_t descriptor_count,
                                                RcRegistryWriterKind);
RcRegistryResult resource_effects_add_pinned_image(ResourceCommandEffects *, uint64_t image, const RcInterval *, uint32_t count);
// Unsupported semantic writers retain unknown authority only if a GPU command is actually emitted.
void resource_effects_opaque(ResourceCommandEffects *);
void resource_effects_opaque_commit(void);
// Protect canonical outputs when a bounded declaration is unavailable. Preparation alone does not make the
// guard foreign. Executed unknown output joins the registry's recoverable unresolved guard at completion.
RcRegistryResult resource_effects_opaque_intervals(ResourceCommandEffects *, RcRegistryWrite *out_optional);
// After actual recording, report exhaustive coverage for the active command's canonical guard. Copies ranges.
RcRegistryResult resource_effects_resolve_opaque_intervals(const RcSourceRange *written, uint32_t written_count,
                                                          const RcSourceRange *uncertain, uint32_t uncertain_count);
int resource_effects_read_allowed(const ResourceCommandEffects *, uint64_t addr, uint64_t size);
int resource_effects_read_allowed_range(const ResourceCommandEffects *, RcSourceRange);
ResourceCommandEffects *resource_effects_enter(ResourceCommandEffects *);
void resource_effects_leave(ResourceCommandEffects *previous);
// A successful guest draw/dispatch/output command was emitted in the current scope. Preparation and barriers
// alone must not call this; output coverage missing at the recording boundary remains conservatively unknown.
void resource_effects_emitted(void);
int resource_effects_before_emission(const ResourceCommandEffects *);
int resource_effects_unrecorded(const ResourceCommandEffects *);
int resource_effects_buffer_prepare(uint64_t addr, uint64_t size, int cpu_visible);
int resource_effects_buffer_prepare_intervals(const RcInterval *, uint32_t count, int cpu_visible);
void resource_effects_buffer_prepare_native(const RcInterval *, uint32_t count, uint64_t address,
                                            RcRegistryBufferLocation);
// Tag an actual retained descriptor for may-write provenance only. This must not publish exact write coverage.
void resource_effects_buffer_access_native(const RcInterval *, uint32_t count, uint64_t address,
                                           RcRegistryBufferLocation);
void resource_effects_buffers_commit(void);
// Transfer the raw and all exact mapped declarations to the CPU result callback as one ownership change.
// Refusal leaves the declarations and caller-owned output unchanged.
int resource_effects_buffer_result_take(uint64_t address, uint64_t size, const RcInterval *, uint32_t count,
                                        RcRegistryWrite *raw, RcRegistryWrite *mapped);
int resource_effects_image_prepare(uint64_t image, uint64_t addr, uint64_t size);
int resource_effects_image_prepare_intervals(uint64_t image, const RcInterval *, uint32_t count);
// Returns 1 for the exact declared image and backing, 0 if that image has no guest output, -1 on a mismatch.
int resource_effects_image_prepare_pinned(uint64_t image, const RcInterval *, uint32_t count);
void resource_effects_image_written(uint64_t image, uint64_t addr);
void resource_effects_image_written_interval(uint64_t image, RcInterval);
void resource_effects_image_owned(uint64_t image, uint64_t addr, RcRegistryWrite hold);
void resource_effects_image_owned_interval(uint64_t image, RcInterval, RcRegistryWrite hold);
int resource_effects_image_emitted_intervals(uint64_t image, const RcInterval *, const RcRegistryWrite *,
                                              uint32_t count, RcRegistryPosition output, int first_write);
void resource_effects_image_record_extents(uint64_t image, const RcRegistryImageWriteExtent *, uint32_t count);
// Actual operation recording has finished (after any retry), not prediction/preparation. Complete recorded image
// claims may publish their exact representation; missing/prepared-only claims remain unresolved until disposal.
// emitted is persistent evidence that this operation recorded GPU work; missing image coverage then retains the
// declared output range through completion instead of treating absent callbacks as a skipped command.
// The selected exact physical output's phase never began, even if other phases emitted commands.
void resource_effects_cancel_unissued_image(ResourceCommandEffects *, uint64_t image);
void resource_effects_recorded(ResourceCommandEffects *, int emitted);
void resource_effects_release(ResourceCommandEffects *);

typedef struct {
    uint64_t image, view, address, serial;
    uint32_t slot, native_format, guest_format, aspect, level, layer, layers, samples, layout, load, store;
    uint32_t width, height;
    int32_t x, y;
    uint32_t rect_width, rect_height;
    uint8_t pinned, complete_load, bc;
} ResourceImageLineageTarget;
enum { IMAGE_TERM_SAMPLE = 1, IMAGE_TERM_OWNER_RELEASE, IMAGE_TERM_REGISTRY_FINISH, IMAGE_TERM_BASELINE };
typedef struct { uint64_t begin, end; } ResourceImageTerminalSpan;
typedef struct {
    const char *label;
    RcInterval image_range;
    RcRegistryPosition position, frontier;
    RcRegistryWrite writer;
    uint64_t image, alloc, identity, other, meaningful, native_offset, span_first;
    uint32_t type, opcode, detail, state, flags, width, height, format, span_count;
} ResourceImageTerminalEvent;
int resource_image_terminal_lineage_on(void);
void resource_image_terminal_lineage_note(ResourceImageTerminalEvent, const ResourceImageTerminalSpan *, uint32_t count);
void resource_image_terminal_lineage_sample(RcRegistryPosition, uint32_t opcode, uint64_t program,
    uint64_t registration, uint64_t image, uint64_t address, uint32_t logical, uint32_t width, uint32_t height,
    uint32_t format);
void resource_image_terminal_lineage_report(RcRegistryPosition read, RcRegistryWrite blocker,
    RcRegistryPosition output, uint64_t registration, RcInterval demanded);

void resource_effects_lineage_origin(ResourceCommandEffects *, uint32_t opcode, uint64_t program_serial);
void resource_effects_lineage_target(RcRegistryPosition output, const ResourceImageLineageTarget *);
void resource_effects_lineage_report(RcRegistryWrite blocker, RcRegistryPosition output, RcInterval demand);
void resource_effects_report(uint64_t frame);
