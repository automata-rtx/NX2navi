#pragma once

// The prologue has already recorded the actual copy commands for this part. Attach their
// ownership after the optional guest command body has been accepted or canceled.
void vk_mem_mirror_part_seal(uint64_t fence);
