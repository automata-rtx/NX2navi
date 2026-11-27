#include "vk_named_record_schedule.h"
#include <assert.h>
#include <stdio.h>

static uint8_t commands[72];

// A named interval is interrupted once. The ordinary walk retries the pending operation, then reaches another group.
static unsigned openings(int policy) {
    VkNamedRecordWalk walk = {.commands = commands, .bytes = sizeof commands};
    const uint8_t *tail = commands + 40;
    unsigned starts = 0;
    if (policy == VK_NAMED_RECORD_OFF) return starts;
    assert(vk_named_record_walk_start(&walk, commands + 8, tail));
    ++starts;
    vk_named_record_walk_finish(policy == VK_NAMED_RECORD_ADAPTIVE ? &walk : NULL, 1);
    if (!vk_named_record_walk_limit(&walk, commands + 24)) ++starts;
    if (policy == VK_NAMED_RECORD_ADAPTIVE) {
        assert(vk_named_record_walk_limit(&walk, commands + 24) == tail);
        assert(vk_named_record_walk_limit(&walk, commands + 32) == tail);
        assert(!vk_named_record_walk_start(&walk, commands + 24, tail));
    }
    assert(!vk_named_record_walk_limit(&walk, tail));
    assert(vk_named_record_walk_start(&walk, tail, commands + 64));
    ++starts;
    assert(!vk_named_record_walk_finish(&walk, 0));
    assert(!vk_named_record_walk_limit(&walk, commands + 48));
    return starts;
}

int main(void) {
    assert(vk_named_record_schedule(NULL) == VK_NAMED_RECORD_ADAPTIVE);
    assert(vk_named_record_schedule("auto") == VK_NAMED_RECORD_ADAPTIVE);
    assert(vk_named_record_schedule("0") == VK_NAMED_RECORD_OFF);
    assert(vk_named_record_schedule("1") == VK_NAMED_RECORD_ON);
    assert(openings(VK_NAMED_RECORD_OFF) == 0);
    assert(openings(VK_NAMED_RECORD_ON) == 3);
    assert(openings(VK_NAMED_RECORD_ADAPTIVE) == 2);

    VkNamedRecordWalk parent = {.commands = commands, .bytes = sizeof commands};
    VkNamedRecordWalk nested = parent;
    assert(vk_named_record_walk_start(&parent, commands + 8, commands + 40));
    assert(vk_named_record_walk_finish(&parent, 1));
    // A nested continuation can even use the same retained command copy at another position.
    assert(vk_named_record_walk_start(&nested, commands + 16, commands + 48));
    assert(vk_named_record_walk_finish(&nested, 1));
    assert(vk_named_record_walk_limit(&nested, commands + 32) == commands + 48);
    assert(vk_named_record_walk_limit(&parent, commands + 32) == commands + 40);
    assert(!vk_named_record_walk_limit(&parent, commands + 64));
    assert(!vk_named_record_walk_start(&parent, commands + 16, commands + sizeof commands));
    assert(!vk_named_record_walk_start(&parent, commands + 16, commands + 8));
    assert(!vk_named_record_walk_start(&(VkNamedRecordWalk){0}, commands, commands + 8));
    assert(vk_named_record_walk_start(&parent, commands + 16, commands + 40));
    assert(vk_named_record_walk_finish(&parent, 1));
    assert(!vk_named_record_walk_limit(&parent, commands + 8));
    puts("Named scheduler matched explicit modes and bounded interrupted, nested and later ranges.");
}
