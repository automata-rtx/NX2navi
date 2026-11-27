#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

typedef uintptr_t VkImage;
#include "vk_native_effects.h"

typedef struct {
    RcRegistryPosition writer, blocked;
    RcSourceRange affected;
    VkImage writer_image, affected_image;
    uint64_t writer_batch, block_batch;
    unsigned opcode, roles, slot;
    int record_seen, emitted, actual_same_image;
    VkNativeEffectResult reason;
} VkNativeOutputReason;

typedef int PlatMutex;
#define PLAT_MUTEX_INIT 0
static unsigned locks, seals, callbacks;
static void plat_mutex_lock(PlatMutex *m) { assert(!(*m)++); ++locks; }
static void plat_mutex_unlock(PlatMutex *m) { assert((*m)-- == 1); }
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
static void rt_log(const char *fmt, ...) { (void)fmt; }
static int rt_knob(const char *name, const char *fallback) { (void)name; (void)fallback; return 0; }
static int frame_step_world_us(void) { return 0; }
static uint64_t topology = 1;
uint64_t vk_native_effect_topology(void) { return topology; }
void vk_native_effect_note_typed(VkNativeEffectSet *set, uint64_t address, uint64_t bytes, VkImage image,
                                 uint32_t slot, RcRegistryWriterKind kind, unsigned role) {
    (void)set; (void)address; (void)bytes; (void)image; (void)slot; (void)kind; (void)role;
    abort();
}

static RcRegistry *registry;
static RcRegistry *test_registry(void) { return registry; }
#define rc_registry_runtime test_registry
#include "vk_native_effect_history.inc"

typedef struct { uint64_t fence, resource_op, resource_next; } VkExec;
typedef struct { uint32_t op; } op_hdr;
static const void *nvn_op_payload(const op_hdr *op) { return op; }
static RcInterval mapped = {100, 1, {1, 0, 16}};
static void *vk_exec_effects_declare(VkExec *ex, uint32_t opcode, const void *payload, RcRegistryPosition output) {
    assert(payload && ex->resource_op * 2 + 1 == output.ordinal);
    assert(rc_registry_position_open(registry, (RcRegistryPosition){output.scene, output.ordinal - 1}));
    assert(!rc_registry_position_open(registry, output));
    ++callbacks;
    VkNativeEffectSet effects = {.topology = topology, .count = 1, .observed_opcode = opcode,
        .extents = {{.range = mapped.range, .image = 9, .slot = 1, .address = mapped.address,
                     .mapping = mapped.mapping, .kind = RC_REGISTRY_IMAGE, .observed_roles = VN_OUT_OBS_IMAGE}}};
    vk_native_effect_publish(output, &effects);
    return ex;
}
static RcRegistryResult counted_seal(RcRegistry *r, RcRegistryPosition position) {
    ++seals;
    return rc_registry_declare_through(r, position);
}
#define CADENCE_SCOPE(name, phase) ((void)0)
static int route_cadence_work_capture = 1;
static uint64_t kern_now_ns(void) { static uint64_t ns; return ++ns; }
#define NVN_EXEC_STATE_INPUT 32
static unsigned nvn_record_exec_flags(unsigned opcode) { return opcode == 456 ? NVN_EXEC_STATE_INPUT : 0; }
#define rc_registry_declare_through counted_seal
#include "state-declare-integration.inc"
#undef rc_registry_declare_through

static void compiled_span_keeps_cuts(void) {
    VkExec ex = {.fence = 1};
    const op_hdr writer_op = {123}, state_op = {456};
    const RcRegistryPosition writer = {1, 3}, state_last = {1, 11};
    assert(resource_declare(&ex, &writer_op, 1, 0) == &ex);
    assert(seals == 2 && callbacks == 1);
    assert(vk_native_output_watch(mapped, writer, 9, 1, 1));
    unsigned before = locks;
    uint64_t publication = native_effect_publication;
    assert(resource_declare(&ex, &state_op, 4, 1) == NULL);
    assert(seals == 3 && callbacks == 1 && locks == before + 1);
    assert(ex.resource_op == 2 && ex.resource_next == 5);
    assert(native_effect_publication == publication + 4);
    assert(!native_effect_gapped && native_effect_cursor.ordinal == state_last.ordinal);
    for (uint64_t ordinal = 4; ordinal <= state_last.ordinal; ++ordinal) {
        const RcRegistryPosition at = {1, ordinal};
        assert(rc_registry_position_open(registry, at));
        if (!(ordinal & 1)) continue;
        const NativeEffectDeclaration *entry = native_effect_slot((ordinal / 2) % NATIVE_EFFECT_HISTORY);
        assert(native_effect_at(entry, at) && entry->publication == ++publication);
        assert(entry->effects.topology == topology && !entry->effects.unknown && !entry->effects.count);
        assert(entry->effects.observed_opcode == UINT32_MAX && !entry->origins.count);
    }
    assert(!rc_registry_position_open(registry, (RcRegistryPosition){1, 12}));
    assert(vk_native_effect_writer_check(mapped.range, writer, 9, 1) == VK_NATIVE_EFFECT_READY);
    assert(vk_native_effect_buffer_window((RcRegistryPosition){1, 4}, (RcRegistryPosition){1, 10},
            topology, &mapped.range, 1) == 1);
    assert(vk_native_output_watch(mapped, writer, 9, 2, 1));
    RcRegistryPosition selected;
    VkImage image;
    uint64_t owner, batch;
    assert(vk_native_output_candidate(mapped, state_last, &selected, &image, &owner, &batch) == VK_NATIVE_EFFECT_READY);
    assert(selected.ordinal == writer.ordinal && image == 9 && batch == 1);
    assert(resource_declare(&ex, &writer_op, 1, 0) == &ex);
    assert(seals == 5 && callbacks == 2);
    VkNativeOutputReason reason;
    assert(vk_native_output_reason_read(mapped, (RcRegistryPosition){1, 13}, &reason));
    assert(reason.reason == VK_NATIVE_EFFECT_CONFLICT && reason.blocked.ordinal == 13 && reason.opcode == writer_op.op);
}

static void topology_and_ring_bounds(void) {
    VkExec ex = {.fence = 2};
    const op_hdr writer_op = {123}, state_op = {456};
    assert(resource_declare(&ex, &writer_op, 1, 0) == &ex);
    assert(vk_native_output_watch(mapped, (RcRegistryPosition){2, 3}, 9, 2, 1));
    ++topology;
    assert(resource_declare(&ex, &state_op, 4, 1) == NULL);
    VkNativeOutputReason reason;
    assert(vk_native_output_reason_read(mapped, (RcRegistryPosition){2, 11}, &reason));
    assert(reason.reason == VK_NATIVE_EFFECT_TOPOLOGY && reason.blocked.ordinal == 5);
    for (unsigned i = 0; i < NATIVE_EFFECT_HISTORY / 8; ++i)
        assert(resource_declare(&ex, &state_op, 8, 1) == NULL);
    assert(!native_effect_gapped && native_effect_cursor.ordinal == ex.resource_next * 2 + 1);
    assert(vk_native_effect_writer_check(mapped.range, (RcRegistryPosition){2, 3}, 9, 1) == VK_NATIVE_EFFECT_UNSEALED);
    const RcRegistryPosition last = {2, native_effect_cursor.ordinal};
    const NativeEffectDeclaration *entry = native_effect_slot((last.ordinal / 2) % NATIVE_EFFECT_HISTORY);
    assert(native_effect_at(entry, last) && !entry->effects.unknown);
    vk_native_effect_unordered((RcRegistryPosition){2, last.ordinal - 3});
    assert(vk_native_effect_buffer_window((RcRegistryPosition){2, last.ordinal - 7},
        (RcRegistryPosition){2, last.ordinal - 1}, topology, &mapped.range, 1) == 0);
}

// An independently stored entry per operation is the reference for a shared state span.
// Exercise mixed opcodes, unordered mutations, partial wraps, patches and changes in topology.
static void check_compacted_history(void) {
    static struct { uint64_t ordinal, publication, topology; uint32_t opcode; int unknown; } ref[NATIVE_EFFECT_HISTORY];
    const uint32_t scene = 5;
    vk_native_effect_begin(scene);
    uint64_t publication = native_effect_publication, next = 3;
    uint32_t random = 719;
    for (unsigned round = 0; round < 3000; ++round) {
        random = random * 1664525u + 1013904223u;
        uint32_t count = (random >> 22) % 48 + 1;
        if (round % 47 == 0) ++topology;
        uint64_t first = round % 29 == 0 && next > 51 ? next - 50 : next;
        uint32_t opcode = count == 1 ? 456 : UINT32_MAX;
        vk_native_effect_publish_state((RcRegistryPosition){scene, first}, count, opcode);
        for (unsigned i = 0; i < count; ++i) {
            uint64_t o = first + 2ull * i;
            unsigned slot = o / 2 % NATIVE_EFFECT_HISTORY;
            ref[slot] = (typeof(ref[0])){o, ++publication, topology, opcode, 0};
        }
        if (next < first + 2ull * count) next = first + 2ull * count;
        unsigned probe = (random >> 10) % count;
        uint64_t o = first + 2ull * probe;
        if (round % 7 == 0) {
            vk_native_effect_unordered((RcRegistryPosition){scene, o});
            ref[o / 2 % NATIVE_EFFECT_HISTORY].unknown = 1;
        }
        if (round % 97 == 0 || round == 2999) {
            for (unsigned j = 0; j < NATIVE_EFFECT_HISTORY; ++j) if (ref[j].ordinal) {
                const NativeEffectDeclaration *entry = native_effect_slot(j);
                assert(entry->ordinal == ref[j].ordinal && entry->publication == ref[j].publication);
                assert(entry->effects.topology == ref[j].topology && entry->effects.unknown == ref[j].unknown);
                assert(entry->effects.observed_opcode == ref[j].opcode && entry->effects.count == 0);
                unsigned run = native_state_run(ref[j].ordinal, ref[j].topology);
                for (unsigned k = 0; k < run; ++k) {
                    assert(j + k < NATIVE_EFFECT_HISTORY && ref[j + k].ordinal == ref[j].ordinal + 2ull * k);
                    assert(ref[j + k].topology == ref[j].topology && !ref[j + k].unknown);
                }
            }
        }
    }
    VkExec ex = {.fence = 6};
    const op_hdr state = {456};
    unsigned before = callbacks, prefix = seals;
    assert(!resource_declare(&ex, &state, 1, 0) && callbacks == before && seals == prefix + 1);
    assert(native_effect_slot(1)->effects.observed_opcode == 456);
}

int main(void) {
    registry = rc_registry_create((RcRegistryConfig){16, 8, 4});
    assert(registry);
    compiled_span_keeps_cuts();
    topology_and_ring_bounds();
    check_compacted_history();
    rc_registry_destroy(registry);
    puts("State declarations preserve positions, writer and watch boundaries, topology, and history retention.");
    return 0;
}
