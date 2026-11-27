#include <assert.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VK_POOL_TEX = 32768, VK_POOL_KINDS = 16 };
typedef uint64_t VkImage, VkImageView;
typedef uint64_t VkTextureTableCut;
typedef struct NamedTableBase NamedTableBase;
typedef struct { uint64_t scene, ordinal; } RcRegistryPosition;
typedef struct { uint64_t backing, offset, size; } RcSourceRange;
typedef struct { unsigned refs; } VkTextureTableViewHold;

#include "prefix_types.inc"

static struct {
    uint64_t projection_epoch;
    NamedTableBase *frozen;
    const VkTextureTableCut *cut;
    unsigned installed, live, kinds, native_by_kind[VK_POOL_KINDS];
    RcRegistryPosition position;
    struct { unsigned at[VK_POOL_TEX], deadline[VK_POOL_TEX]; } frontier;
    uint64_t registrations[VK_POOL_TEX];
    uint8_t retry[VK_POOL_TEX];
    RcSourceRange authored[VK_POOL_TEX], resolved[VK_POOL_TEX];
    VkTextureTableViewHold *holds[VK_POOL_KINDS * VK_POOL_TEX];
} named_table;
static struct {
    VkImage image[VK_POOL_KINDS * VK_POOL_TEX];
    VkImageView view[VK_POOL_KINDS * VK_POOL_TEX];
} PL;
static VkTextureTableViewHold owners[VK_POOL_KINDS * VK_POOL_TEX];
static int mode;
static unsigned proof_calls, trace_config_calls;
static uint64_t ticks;

static uint64_t vk_texture_table_cut_pool(const VkTextureTableCut *cut) { return cut ? *cut : 0; }
static int rt_knob(const char *name, const char *value) {
    (void)value;
    if (!strcmp(name, "TEXTURE_TABLE_DELTA_TRACE")) return 1;
    if (!strcmp(name, "TEXTURE_TABLE_PREFIX_INDEX")) return mode != 0;
    assert(!strcmp(name, "TEXTURE_TABLE_TRACE"));
    ++trace_config_calls;
    return 0;
}
static void rt_log(const char *fmt, ...) { (void)fmt; abort(); }
static void rt_fatal(const char *message) { fputs(message, stderr); abort(); }
static uint64_t kern_now_ns(void) { return ++ticks; }
static void vk_texture_table_view_hold_retain(VkTextureTableViewHold *h) { assert(h && h->refs); ++h->refs; }
static void vk_texture_table_view_hold_release(VkTextureTableViewHold *h) { assert(h && h->refs); --h->refs; }
static int admitted(uint32_t cell, unsigned k) {
    return cell % 13 && (k == 2 || cell % 7);
}
static int vk_texture_table_prefix_view_locked(const VkTextureTableCut *cut, uint32_t cell,
        uint64_t registration, VkImage image, const VkTextureTableViewHold *hold) {
    uint32_t entry = (uint32_t)image - 1;
    assert(*cut == 19 && entry % VK_POOL_TEX == cell && hold == &owners[entry]);
    assert(registration == cell + 33);
    ++proof_calls;
    return admitted(cell, entry / VK_POOL_TEX);
}
static void *fixture_calloc(size_t count, size_t bytes) {
    if (mode == 2 && count == VK_POOL_TEX && bytes == sizeof(uint16_t)) return NULL;
    return calloc(count, bytes);
}

#define calloc fixture_calloc
#include "prefix_under_test.inc"
#undef calloc

int main(int argc, char **argv) {
    assert(argc == 2);
    mode = atoi(argv[1]);
    const VkTextureTableCut cut = 19, wrong_cut = 36;
    named_table.cut = &cut;
    named_table.installed = 1;
    named_table.kinds = 12;
    named_table.projection_epoch = 5;
    for (uint32_t id = 0; id < VK_POOL_TEX; ++id) {
        if (id >= 32511 && id != 32767) continue;
        ++named_table.live;
        named_table.registrations[id] = id + 33;
        named_table.authored[id] = (RcSourceRange){1,id,17};
        named_table.resolved[id] = (RcSourceRange){7,id*2,17};
        for (unsigned k = 2; k <= 3; ++k) {
            uint32_t entry = k * VK_POOL_TEX + id;
            ++named_table.native_by_kind[k];
            PL.image[entry] = entry + 1;
            PL.view[entry] = entry + 2;
            named_table.holds[entry] = &owners[entry];
            owners[entry].refs = 1;
        }
    }
    assert(!named_table_base_capture(&wrong_cut));
    NamedTableBase *base = named_table_base_capture(&cut);
    assert(base && (base->by_cell != NULL) == (mode == 1));
    assert(base->measure_prefix && base->capture_ns && base->epoch == 5);
    assert(proof_calls == 2 * named_table.live);
    uint64_t signatures[3] = {0};
    for (unsigned i = 0; i < VK_POOL_TEX; ++i) {
        uint32_t id = i * 7 % VK_POOL_TEX;
        TextureTableCell cell = {.id=id};
        RcRegistryPosition position = {9,84};
        const uint32_t kinds = i % 3 ? 12 : 8;
        unsigned expected = 0;
        if (named_table.registrations[id])
            for (unsigned k = 2; k <= 3; ++k)
                if ((kinds & (1u << k)) && admitted(id, k)) expected |= 1u << k;
        uint32_t retained = named_table_apply_prefix(base, position, kinds, &cell);
        assert(retained == expected);
        ++signatures[retained == kinds ? 0 : retained ? 1 : 2];
        if (!retained) { assert(!cell.registration && !cell.refresh_by.scene); continue; }
        assert(cell.registration == id + 33 && cell.authored.offset == id && cell.resolved.offset == id*2);
        assert(cell.refresh_by.scene == position.scene && cell.refresh_by.ordinal == position.ordinal + 1);
        for (unsigned k = 2; k <= 3; ++k) {
            if (!(retained & (1u << k))) { assert(!cell.views[k].hold); continue; }
            uint32_t entry = k * VK_POOL_TEX + id;
            assert(cell.views[k].image == PL.image[entry] && cell.views[k].view == PL.view[entry]);
            assert(cell.views[k].hold == &owners[entry] && owners[entry].refs == 3);
            vk_texture_table_view_hold_release(cell.views[k].hold);
        }
    }
    assert(signatures[0] && signatures[1] && signatures[2]);
    named_table_base_release(base);
    for (unsigned i = 0; i < VK_POOL_KINDS * VK_POOL_TEX; ++i)
        assert(owners[i].refs == (PL.image[i] != 0));
    printf("{\"mode\":%d,\"proof_calls\":%u,\"trace_config_calls\":%u,\"signatures\":[%" PRIu64 ",%" PRIu64 ",%" PRIu64 "]}\n",
        mode, proof_calls, trace_config_calls, signatures[0], signatures[1], signatures[2]);
    return 0;
}
