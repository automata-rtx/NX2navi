#pragma once

#include <stdint.h>
#include <string.h>

enum { VK_BS_SLOTS = 96, VK_BS_BYTES = 1536, VK_BS_WORD_LIMIT = 256, VK_BS_BANK = 32 };
enum { VK_BS_UBO, VK_BS_SSBO, VK_BS_IMAGE, VK_BS_TEXEL, VK_BS_SUPPORT, VK_BS_KINDS };
enum {
    VK_BS_INCOMPLETE, VK_BS_NO_PRIOR, VK_BS_LIFETIME, VK_BS_ORDER, VK_BS_SHAPE,
    VK_BS_SPECIAL, VK_BS_POOL_UNPROVEN, VK_BS_SIDE_EFFECTS, VK_BS_PACKET_SHAPE,
    VK_BS_RESULTS
};
enum {
    VK_BS_WRITE = 1u << 0, VK_BS_REGULAR = 1u << 1, VK_BS_CPU_IMAGE = 1u << 2,
    VK_BS_INLINE = 1u << 3, VK_BS_PUBLICATION = 1u << 4, VK_BS_CUSTODY = 1u << 5,
    VK_BS_IMAGE_USE = 1u << 6, VK_BS_ISSUE_EFFECTS = 7
};
enum { VK_BS_LIVE, VK_BS_PREPARED, VK_BS_STABLE, VK_BS_MEMO, VK_BS_PATHS };
enum { VK_BS_UBO_WORK, VK_BS_READ_IMAGE_WORK, VK_BS_FALLBACK_WORK, VK_BS_OTHER_WORK,
       VK_BS_AUTH_WORK, VK_BS_ISSUE_WORK, VK_BS_TIMES };
enum {
    VK_BS_EXACT = 1u << 0, VK_BS_CPU_GATE = 1u << 1, VK_BS_NATIVE_OUTPUT = 1u << 2,
    VK_BS_PLANE = 1u << 3, VK_BS_SUBSTITUTE = 1u << 4, VK_BS_WRITABLE = 1u << 5,
    VK_BS_NO_PACKED = 1u << 6, VK_BS_PRODUCER_GATES = 7
};

typedef struct {
    uint64_t descriptor[3];
    uint32_t type, slot;
    uint16_t byte_start, byte_count;
    uint8_t kind, captured;
} VkBindingShadowSlot;

typedef struct {
    uint64_t context, owner, command, fence, incarnation, capture;
    uint64_t program, layout, scene, ordinal, frame;
    uint64_t producer_ns, emit_ns, pool_ns, observer_ns;
    uint64_t phase_ns[VK_BS_TIMES];
    uint32_t proof[VK_BS_KINDS];
    uint64_t pool_set;
    uint32_t count, byte_count, effects, gates;
    uint16_t opcode;
    uint8_t ready, issued, described, special, pool, path;
    VkBindingShadowSlot slots[VK_BS_SLOTS];
    uint8_t bytes[VK_BS_BYTES];
} VkBindingShadowPacket;

typedef struct {
    uint32_t result, equal[VK_BS_KINDS], changed[VK_BS_KINDS];
    uint32_t offset[2], same_bytes[2], changed_bytes[2], unknown_bytes[2];
} VkBindingShadowDelta;

static inline int vk_bs_same_layout(const VkBindingShadowPacket *a, const VkBindingShadowPacket *b) {
    return a->context == b->context && a->program == b->program && a->layout == b->layout &&
        a->opcode == b->opcode;
}

static inline int vk_bs_same_owner(const VkBindingShadowPacket *a, const VkBindingShadowPacket *b) {
    return a->owner && a->owner == b->owner && a->command && a->command == b->command &&
        a->fence && a->fence == b->fence && a->incarnation == b->incarnation &&
        a->capture == b->capture;
}

static inline int vk_bs_add_bytes(VkBindingShadowPacket *p, VkBindingShadowSlot *s, const uint8_t *bytes,
                                  uint64_t count) {
    if (!bytes || !count || count > VK_BS_WORD_LIMIT || count > VK_BS_BYTES - p->byte_count) return 0;
    s->byte_start = (uint16_t)p->byte_count;
    s->byte_count = (uint16_t)count;
    s->captured = 1;
    memcpy(p->bytes + p->byte_count, bytes, (size_t)count);
    p->byte_count += (uint32_t)count;
    return 1;
}

static inline VkBindingShadowDelta vk_bs_compare(const VkBindingShadowPacket *p, const VkBindingShadowPacket *prior) {
    VkBindingShadowDelta d = {0};
    if (!p->ready || !p->issued || !p->described || p->count > VK_BS_SLOTS) return d;
    if (!prior) { d.result = VK_BS_NO_PRIOR; return d; }
    if (!vk_bs_same_owner(p, prior)) { d.result = VK_BS_LIFETIME; return d; }
    if (!p->scene || p->scene != prior->scene || p->ordinal <= prior->ordinal) {
        d.result = VK_BS_ORDER;
        return d;
    }
    if (p->count != prior->count) { d.result = VK_BS_SHAPE; return d; }
    for (uint32_t i = 0; i < p->count; ++i) {
        const VkBindingShadowSlot *a = &prior->slots[i], *b = &p->slots[i];
        if (a->kind != b->kind || a->slot != b->slot || a->type != b->type || b->kind >= VK_BS_KINDS) {
            d = (VkBindingShadowDelta){.result = VK_BS_SHAPE};
            return d;
        }
        if (!memcmp(a->descriptor, b->descriptor, sizeof a->descriptor)) {
            ++d.equal[b->kind];
            continue;
        }
        ++d.changed[b->kind];
        // Exact bytes and the physical offset describe separate properties of the selected input.
        if (b->kind <= VK_BS_SSBO && a->descriptor[0] && a->descriptor[0] == b->descriptor[0] &&
            a->descriptor[2] == b->descriptor[2] && a->descriptor[1] != b->descriptor[1]) {
            ++d.offset[b->kind];
            if (!(a->captured && b->captured) || !a->byte_count || a->byte_count != b->byte_count ||
                a->byte_start + a->byte_count > prior->byte_count ||
                b->byte_start + b->byte_count > p->byte_count) ++d.unknown_bytes[b->kind];
            else if (memcmp(prior->bytes + a->byte_start, p->bytes + b->byte_start, a->byte_count))
                ++d.changed_bytes[b->kind];
            else ++d.same_bytes[b->kind];
        }
    }
    // Equal handles and even equal captured bytes are observational. Current writer, alias and publication
    // authorization still belong to the replay owner and must be established by any eventual consumer.
    d.result = p->special ? VK_BS_SPECIAL : p->pool ? VK_BS_POOL_UNPROVEN :
        p->effects ? VK_BS_SIDE_EFFECTS : VK_BS_PACKET_SHAPE;
    return d;
}
