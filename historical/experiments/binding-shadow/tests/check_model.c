#include <assert.h>
#include "vk_binding_shadow_model.h"

static VkBindingShadowPacket sample(void) {
    VkBindingShadowPacket p = {.context = 1, .owner = 2, .command = 3, .fence = 4, .incarnation = 5,
        .capture = 6, .program = 7, .layout = 8, .scene = 9, .ordinal = 10, .opcode = 11,
        .count = VK_BS_KINDS, .ready = 1, .issued = 1, .described = 1};
    for (unsigned i = 0; i < VK_BS_KINDS; ++i)
        p.slots[i] = (VkBindingShadowSlot){.type = i, .slot = i | 0x1000000, .kind = i,
                                          .descriptor = {12 + i, 16 + i, 4}};
    return p;
}

int main(void) {
    VkBindingShadowPacket prior = sample(), now = prior;
    ++now.ordinal;
    VkBindingShadowDelta d = vk_bs_compare(&now, &prior);
    assert(d.result == VK_BS_PACKET_SHAPE);
    for (unsigned i = 0; i < VK_BS_KINDS; ++i) assert(d.equal[i] == 1 && d.changed[i] == 0);
    assert(vk_bs_compare(&now, NULL).result == VK_BS_NO_PRIOR);
    now = prior;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_ORDER);
    ++now.ordinal;
    ++now.capture;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_LIFETIME);
    now.capture = prior.capture;
    ++now.fence;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_LIFETIME);
    now.fence = prior.fence;
    ++now.incarnation;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_LIFETIME);
    now.incarnation = prior.incarnation;
    ++now.scene;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_ORDER);
    now.scene = prior.scene;
    ++now.slots[0].type;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_SHAPE);
    now.slots[0].type = prior.slots[0].type;
    ++now.layout;
    assert(!vk_bs_same_layout(&now, &prior));
    now.layout = prior.layout;
    now.issued = 0;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_INCOMPLETE);
    now.issued = 1;
    now.pool = 1;
    now.pool_set = prior.pool_set = 10;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_POOL_UNPROVEN);
    now.pool = 0;
    now.effects = VK_BS_WRITE | VK_BS_REGULAR | VK_BS_CPU_IMAGE;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_SIDE_EFFECTS);
    now.special = 1;
    assert(vk_bs_compare(&now, &prior).result == VK_BS_SPECIAL);
    now.special = 0;
    now.effects = 0;
    ++now.slots[VK_BS_UBO].descriptor[1];
    ++now.slots[VK_BS_SSBO].descriptor[1];
    ++now.slots[VK_BS_IMAGE].descriptor[1];
    uint8_t captured[4] = {1, 2, 3, 4};
    assert(vk_bs_add_bytes(&prior, &prior.slots[VK_BS_UBO], captured, sizeof captured));
    assert(vk_bs_add_bytes(&now, &now.slots[VK_BS_UBO], captured, sizeof captured));
    assert(vk_bs_add_bytes(&prior, &prior.slots[VK_BS_SSBO], captured, sizeof captured));
    captured[0]++;
    assert(vk_bs_add_bytes(&now, &now.slots[VK_BS_SSBO], captured, sizeof captured));
    d = vk_bs_compare(&now, &prior);
    assert(d.offset[VK_BS_UBO] == 1 && d.same_bytes[VK_BS_UBO] == 1 && !d.changed_bytes[VK_BS_UBO]);
    assert(d.offset[VK_BS_SSBO] == 1 && !d.same_bytes[VK_BS_SSBO] && d.changed_bytes[VK_BS_SSBO] == 1);
    assert(d.changed[VK_BS_IMAGE] == 1);
    now.slots[VK_BS_UBO].byte_start = VK_BS_BYTES;
    d = vk_bs_compare(&now, &prior);
    assert(d.offset[VK_BS_UBO] == 1 && d.unknown_bytes[VK_BS_UBO] == 1);
    assert(!vk_bs_add_bytes(&now, &now.slots[VK_BS_UBO], captured, VK_BS_WORD_LIMIT + 1));
    return 0;
}
