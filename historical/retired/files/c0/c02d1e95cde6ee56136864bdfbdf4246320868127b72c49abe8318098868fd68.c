#include <stdio.h>
#include <stddef.h>
#include "vk.h"
int main(void) {
    printf("state %zu feedback %zu blend %zu end %zu\n", sizeof(VkPipeState),
    offsetof(VkPipeState, feedback), offsetof(VkPipeState, blend),
    offsetof(VkPipeState, vstream) + sizeof(((VkPipeState *)0)->vstream));
}