// Offline model of ownership for the named 2D, 2D array and sampler descriptor arrays.
#pragma once
#include <stdint.h>
#include <string.h>

enum {
    TABLE_IMAGE_CELLS = 32768,
    TABLE_SAMPLER_CELLS = 4096,
    TABLE_PAGE_SHIFT = 6,
    TABLE_PAGE_SIZE = 1 << TABLE_PAGE_SHIFT,
    TABLE_IMAGE_ROOTS = TABLE_IMAGE_CELLS / TABLE_PAGE_SIZE,
    TABLE_SAMPLER_ROOTS = TABLE_SAMPLER_CELLS / TABLE_PAGE_SIZE,
    TABLE_ROOTS = 2 * TABLE_IMAGE_ROOTS + TABLE_SAMPLER_ROOTS,
    TABLE_MARKS = 2 * TABLE_IMAGE_CELLS,
    // The probe uses small fixed leases, plus a permanently initialized slot/page 0.
    ARENA_PAGES = 12,
    ARENA_SLOTS = 8,
    ARENA_ROOTS = 4
};

typedef struct {
    uint64_t owner;
    unsigned pages;
} ArenaSlot;

typedef struct {
    unsigned roots;
    unsigned family;
} ArenaPage;

typedef struct {
    unsigned users; // One table owner, plus one reference for each unfinished fence.
    unsigned sealed; // A root that reached a draw is immutable until all table and fence holds end.
    uint32_t *index;
} ArenaRoot;

typedef struct {
    ArenaSlot slot[3][ARENA_SLOTS];
    ArenaPage page[ARENA_PAGES];
    uint32_t *values;
    uint64_t descriptor_installs, page_copies, root_copies;
} DescriptorArena;

static unsigned arena_root_family(unsigned index) {
    return index / TABLE_IMAGE_ROOTS;
}

static unsigned arena_family_cells(unsigned family) {
    return family == 2 ? TABLE_SAMPLER_CELLS : TABLE_IMAGE_CELLS;
}

static unsigned arena_slot_find(const DescriptorArena *arena, unsigned family, uint64_t owner) {
    for (unsigned slot = 1; slot < ARENA_SLOTS; ++slot)
        if (arena->slot[family][slot].owner == owner) return slot;
    return 0;
}

static unsigned arena_slot_admit(DescriptorArena *arena, unsigned family, uint64_t owner) {
    if (family >= 3 || !owner) return 0;
    unsigned cached = arena_slot_find(arena, family, owner);
    if (cached) return cached;
    for (unsigned slot = 1; slot < ARENA_SLOTS; ++slot) {
        if (arena->slot[family][slot].owner || arena->slot[family][slot].pages) continue;
        arena->slot[family][slot].owner = owner;
        arena->descriptor_installs++;
        return slot;
    }
    return 0;
}

static int arena_slot_retire(DescriptorArena *arena, unsigned family, uint64_t owner) {
    unsigned slot = arena_slot_find(arena, family, owner);
    if (!slot || arena->slot[family][slot].pages) return 0;
    arena->slot[family][slot].owner = 0;
    return 1;
}

static void arena_page_drop(DescriptorArena *arena, uint32_t base) {
    if (!base) return;
    ArenaPage *page = &arena->page[base / TABLE_PAGE_SIZE];
    if (--page->roots) return;
    for (unsigned i = 0; i < TABLE_PAGE_SIZE; ++i) {
        unsigned slot = arena->values[base + i];
        if (slot) arena->slot[page->family][slot].pages--;
    }
}

static int arena_root_clone(DescriptorArena *arena, ArenaRoot *next, const ArenaRoot *previous) {
    if (next->users || (previous && !previous->users) || next == previous) return 0;
    if (previous) memcpy(next->index, previous->index, TABLE_ROOTS * sizeof *next->index);
    else memset(next->index, 0, TABLE_ROOTS * sizeof *next->index);
    for (unsigned i = 0; i < TABLE_ROOTS; ++i) {
        unsigned page = next->index[i] / TABLE_PAGE_SIZE;
        if (page) arena->page[page].roots++;
    }
    next->users = 1;
    next->sealed = 0;
    arena->root_copies++;
    return 1;
}

static int arena_root_hold(ArenaRoot *root) {
    if (!root->users || root->users == UINT32_MAX) return 0;
    root->sealed = 1;
    root->users++;
    return 1;
}

static void arena_root_drop(DescriptorArena *arena, ArenaRoot *root) {
    if (--root->users) return;
    // Peers may still hold the same pages and keep their physical owners resident.
    for (unsigned i = 0; i < TABLE_ROOTS; ++i) arena_page_drop(arena, root->index[i]);
}

static int arena_patch(DescriptorArena *arena, ArenaRoot *root, unsigned family, unsigned logical, unsigned slot) {
    if (root->users != 1 || root->sealed || family >= 3 || logical >= arena_family_cells(family) || slot >= ARENA_SLOTS ||
        (slot && !arena->slot[family][slot].owner)) return 0;
    unsigned at = family * TABLE_IMAGE_ROOTS + logical / TABLE_PAGE_SIZE;
    unsigned offset = logical % TABLE_PAGE_SIZE;
    unsigned previous = root->index[at];
    unsigned old_slot = arena->values[previous + offset];
    if (old_slot == slot) return 1;
    // Even one root can be referenced by an earlier draw. An exclusive root with a shared page forks the page.
    unsigned page = previous / TABLE_PAGE_SIZE;
    if (!page || arena->page[page].roots != 1) {
        for (page = 1; page < ARENA_PAGES && arena->page[page].roots; ++page) {}
        if (page == ARENA_PAGES) return 0;
        unsigned base = page * TABLE_PAGE_SIZE;
        memcpy(arena->values + base, arena->values + previous, TABLE_PAGE_SIZE * sizeof *arena->values);
        arena->page[page] = (ArenaPage){1, arena_root_family(at)};
        for (unsigned i = 0; i < TABLE_PAGE_SIZE; ++i) {
            unsigned mapped = arena->values[base + i];
            if (mapped) arena->slot[family][mapped].pages++;
        }
        arena_page_drop(arena, previous);
        root->index[at] = base;
        arena->page_copies++;
    }
    arena->values[page * TABLE_PAGE_SIZE + offset] = slot;
    if (old_slot) arena->slot[family][old_slot].pages--;
    if (slot) arena->slot[family][slot].pages++;
    return 1;
}
