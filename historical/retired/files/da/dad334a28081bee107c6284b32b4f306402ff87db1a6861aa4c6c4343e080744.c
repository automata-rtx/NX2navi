#include <assert.h>
#include <stdint.h>
#include <stdio.h>

// This is a host test model for the memory side of the selected marker contract. Registry calls are real.
#define RC_REGISTRY_SINGLE_THREADED 1
#include "../../runtime/resource_core_registry.c"

#define OK(call) assert((call) == RC_REGISTRY_OK)

typedef struct {
    uint64_t pool, publication, import_buffer, mirror_buffer, incarnation;
    uint64_t descriptor_address, descriptor_offset, descriptor_size;
    RcInterval word;
    RcRegistryPosition original_read;
} Provider;

typedef struct {
    uint64_t allocation, buffer, offset, part, owner;
    uint32_t bits;
} Marker;

typedef struct {
    Provider provider;
    Marker marker;
    RcRegistryWrite ticket;
    uint64_t tail;
    int prepared, issued;
} Receipt;

typedef struct {
    RcRegistryPosition output;
    RcInterval interval;
    RcRegistryBufferLocation native;
    int observed_recording;        // provider evidence, separate from a definite output
} EarlierAccess;

typedef struct {
    size_t earlier_accesses;
    uint32_t pre[4];
    size_t snapshots;
} TailInput;

static const RcRegistryPosition read = {13917, 35238};
static const RcRegistryPosition output = {13917, 35239};
static const RcRegistryPosition following = {13917, 35240};
static const uint64_t tail = 19;
static const Provider selected = {
    .pool = 42, .publication = 1967, .import_buffer = 8, .mirror_buffer = 9, .incarnation = 1,
    .descriptor_address = UINT64_C(0x2a349a000), .descriptor_offset = 0x2000, .descriptor_size = 0x1840,
    .word = {UINT64_C(0x2a349a020), 13, {14, UINT64_C(0x17349a020), 4}},
    .original_read = {13917, 35238},
};
static const Marker marker = {.allocation = 72, .buffer = 20, .offset = 512, .part = 17, .owner = 55};

static int provider_current(const Provider *expected, const Provider *actual) {
    const RcInterval word = expected->word;
    if (expected->pool != actual->pool || expected->publication != actual->publication ||
        expected->import_buffer != actual->import_buffer || expected->mirror_buffer != actual->mirror_buffer ||
        expected->incarnation != actual->incarnation || expected->descriptor_address != actual->descriptor_address ||
        expected->descriptor_offset != actual->descriptor_offset || expected->descriptor_size != actual->descriptor_size ||
        rc_registry_position_compare(expected->original_read, actual->original_read) ||
        word.address != actual->word.address || word.mapping != actual->word.mapping ||
        !rc_range_equal(word.range, actual->word.range)) return 0;
    return actual->pool && actual->publication && actual->import_buffer && actual->mirror_buffer &&
        actual->incarnation && word.mapping && word.range.backing != RC_GUEST_COMPATIBILITY_BACKING &&
        word.range.size == 4 && !(word.address & 3) && !(word.range.offset & 3) &&
        word.address >= actual->descriptor_address && actual->descriptor_size >= 4 &&
        word.address - actual->descriptor_address <= actual->descriptor_size - 4 &&
        word.address - actual->descriptor_address <= UINT64_MAX - actual->descriptor_offset;
}

static int exact_old_provider(const Provider *p, const EarlierAccess *claim) {
    const RcInterval old = claim->interval;
    const RcInterval word = p->word;
    if (!rc_range_overlap(word.range, old.range)) return 1;
    if (!claim->observed_recording || claim->output.scene != p->original_read.scene ||
        rc_registry_position_compare(claim->output, p->original_read) >= 0 ||
        old.mapping != word.mapping || old.address > word.address || old.range.offset > word.range.offset ||
        old.range.size < 4 || word.range.offset - old.range.offset > old.range.size - 4 ||
        word.address - old.address != word.range.offset - old.range.offset ||
        claim->native.allocation != p->mirror_buffer || claim->native.incarnation != p->incarnation)
        return 0;
    const uint64_t delta = word.address - old.address;
    return delta <= UINT64_MAX - claim->native.offset &&
        claim->native.offset + delta == p->descriptor_offset + (word.address - p->descriptor_address);
}

static int marker_same(const Marker *expected, const Marker *actual) {
    return expected->allocation && expected->buffer && expected->owner && expected->part && !(expected->offset & 3) &&
        expected->allocation == actual->allocation && expected->buffer == actual->buffer &&
        expected->owner == actual->owner && expected->part == actual->part && expected->offset == actual->offset;
}

static int earlier_owners(const Provider *provider, const EarlierAccess *claims, size_t actual_count,
                          const TailInput *input) {
    if (!input || input->earlier_accesses != actual_count || input->snapshots > sizeof input->pre / sizeof input->pre[0])
        return 0;
    for (size_t i = 0; i < actual_count; ++i)
        if (!exact_old_provider(provider, claims + i)) return 0;
    return 1;
}

// A window of exact claims has already been enumerated at the open read under the recorder's ownership.
// The host test models positive slot admission and provider ownership separately from registry declaration.
static int prepare(Receipt *receipt, const Provider *candidate, const EarlierAccess *claims, size_t count,
                   const TailInput *input, Marker admitted) {
    if (receipt->prepared || !provider_current(&selected, candidate) || !earlier_owners(candidate, claims, count, input) ||
        !marker_same(&admitted, &admitted) || admitted.bits)
        return 0;
    *receipt = (Receipt){.provider = *candidate, .marker = admitted, .prepared = 1};
    return 1;
}

static int issue(Receipt *receipt, const Provider *actual, const Marker *bound, uint64_t expected_tail) {
    if (!receipt->prepared || receipt->issued || !provider_current(&receipt->provider, actual) ||
        !marker_same(&receipt->marker, bound) || !bound->part || !expected_tail) return 0;
    receipt->issued = 1;
    receipt->tail = expected_tail;
    return 1;
}

static int completion_current(const Receipt *receipt, const Provider *actual, const Marker *observed,
                              uint64_t completed_tail) {
    return receipt->issued && receipt->tail == completed_tail && provider_current(&receipt->provider, actual) &&
           marker_same(&receipt->marker, observed) && !(observed->bits & ~1u);
}

// Reference for ONE GPU tail store at the word, before the same scene completion.
// For each SNL piece covering the word, replay its full logical delta condition against the final mirror value.
// The production merge must remove this word from other coexisting writeback commands.
static unsigned conditional_tail_store(const TailInput *input, uint32_t observed_bits, uint32_t post, uint32_t *guest) {
    unsigned wrote = observed_bits != 0;
    for (size_t i = 0; i < input->snapshots; ++i)
        wrote |= input->pre[i] != post;
    if (wrote) *guest = post;
    return wrote;
}

static void selected_lifetime(unsigned mode) {
    RcRegistry *registry = rc_registry_create((RcRegistryConfig){16, 16, 4});
    assert(registry);
    RcRegistryHandle word_source, left_source, right_source;
    RcSourceRange word = selected.word.range;
    RcSourceRange left = {word.backing, word.offset - 4, 4}, right = {word.backing, word.offset + 4, 4};
    OK(rc_registry_source(registry, selected.word.address, word, &word_source));
    OK(rc_registry_source(registry, selected.word.address - 4, left, &left_source));
    OK(rc_registry_source(registry, selected.word.address + 4, right, &right_source));
    OK(rc_registry_declare_through(registry, read));

    EarlierAccess claims[] = {
        {{13917, 237}, {UINT64_C(0x2a349a000), 13, {14, UINT64_C(0x17349a000), 0x1840}}, {9, 1, 0x2000}, 1},
        {{13917, 237}, {UINT64_C(0x2a349a020), 13, {14, UINT64_C(0x17349a020), 4}}, {9, 1, 0x2020}, 1},
    };
    TailInput input = {.earlier_accesses = 2, .pre = {73}, .snapshots = 1};
    Receipt receipt = {0};
    assert(!prepare(&receipt, &selected, claims, 1, &input, marker));
    claims[1].native.incarnation++;
    assert(!prepare(&receipt, &selected, claims, 2, &input, marker));
    claims[1].native.incarnation--;
    claims[1].observed_recording = 0;
    assert(!prepare(&receipt, &selected, claims, 2, &input, marker));
    claims[1].observed_recording = 1;
    Marker dirty = marker;
    dirty.bits = 1;
    assert(!prepare(&receipt, &selected, claims, 2, &input, dirty));
    assert(prepare(&receipt, &selected, claims, 2, &input, marker));
    assert(!prepare(&receipt, &selected, claims, 2, &input, marker));

    OK(rc_registry_write_begin_at(registry, word, RC_REGISTRY_BUFFER, output, &receipt.ticket));
    OK(rc_registry_declare_through(registry, output));
    if (mode == 0) {
        OK(rc_registry_write_cancel(registry, receipt.ticket));
        assert(!rc_registry_stats(registry).writers);
        rc_registry_destroy(registry);
        return;
    }
    Provider changed = selected;
    changed.word.mapping++;
    assert(!issue(&receipt, &changed, &marker, tail));
    changed = selected;
    changed.original_read.ordinal += 2;
    assert(!issue(&receipt, &changed, &marker, tail));
    assert(issue(&receipt, &selected, &marker, tail));
    assert(!issue(&receipt, &selected, &marker, tail));
    OK(rc_registry_handoff_through(registry, output));
    OK(rc_registry_write_submit(registry, receipt.ticket, output.scene));
    OK(rc_registry_declare_through(registry, following));
    assert(rc_registry_read_range_at(registry, word, following) == RC_REGISTRY_BLOCKED);
    OK(rc_registry_read_range_at(registry, left, following));
    OK(rc_registry_read_range_at(registry, right, following));
    Marker observed = marker;
    observed.bits = mode == 2 || mode == 4 || mode == 5;
    assert(!completion_current(&receipt, &selected, &observed, tail + 1));
    observed.part++;
    assert(!completion_current(&receipt, &selected, &observed, tail));
    observed.part--;
    assert(completion_current(&receipt, &selected, &observed, tail));

    // The ordered prior SNL captured mirror target 73. Its actual earlier work changed
    // another word. A late CPU target store changes only the coherent import to 91.
    const uint32_t old = 73;
    uint32_t guest[] = {101, 91, 103, 104};
    uint32_t post = old;
    if (observed.bits) {
        const uint32_t atomic_return = post;
        post += mode == 5 ? 7 : 0;
        assert(atomic_return == 73);
    }
    if (mode == 3) {
        post = 74;                            // independently earlier target change
        input.pre[input.snapshots++] = 74;    // later SNL snapshot agrees; earlier delta still matters
    }
    // Existing merge handles the genuine earlier adjacent change, not either CPU-only guard.
    const TailInput neighboring = {.pre = {50}, .snapshots = 1};
    assert(conditional_tail_store(&neighboring, 0, 61, &guest[0]));
    unsigned stored = mode != 4 && conditional_tail_store(&input, observed.bits, post, &guest[1]);
    assert(stored == (mode == 2 || mode == 3 || mode == 5));
    const uint32_t expected[] = {0, 91, 73, 74, 91, 80};
    assert(guest[0] == 61 && guest[1] == expected[mode] && guest[2] == 103 && guest[3] == 104);
    if (mode == 4) {
        // Actual issued word but no positive CPU visibility. It stays foreign without any stale host store.
        OK(rc_registry_write_complete_effects(registry, receipt.ticket, &word, 1, &word, 1));
        assert(rc_registry_read_range_at(registry, word, following) == RC_REGISTRY_BLOCKED);
    } else {
        const unsigned executed = observed.bits != 0;
        OK(rc_registry_write_complete_effects(registry, receipt.ticket, executed ? &word : NULL, executed, NULL, 0));
        RcRegistryObservation observation;
        OK(rc_registry_observe(registry, word_source, 1, &observation));
        assert(observation.content_revision == 1 + executed);
        OK(rc_registry_read_range_at(registry, word, following));
    }
    RcRegistryObservation neighbor;
    OK(rc_registry_observe(registry, left_source, 1, &neighbor));
    assert(neighbor.content_revision == 1);
    OK(rc_registry_observe(registry, right_source, 1, &neighbor));
    assert(neighbor.content_revision == 1);
    rc_registry_destroy(registry);
}

int main(void) {
    for (unsigned mode = 0; mode < 6; ++mode) selected_lifetime(mode);
    puts("retained mirror word receipt model PASS (provider/read, prior mirror 73, late CPU 91, skip 91, add0 73, add7 80, prior delta, adjacent stores, stale generation, foreign)");
    return 0;
}
