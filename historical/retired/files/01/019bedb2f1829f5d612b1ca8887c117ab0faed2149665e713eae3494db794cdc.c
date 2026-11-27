#include <windows.h>
#include <psapi.h>

#define main indirect_fixture_main
#include "../resource-core-hybrid-indirect-descriptors/probe.c"
#undef main

enum { BANK_IMAGES = 32768, BANK_KINDS = 16, BANK_SAMPLERS = 4096, BASE_BANKS = 4, SPARE_BANKS = 4 };

static double elapsed_ms(LARGE_INTEGER start) {
    LARGE_INTEGER end, frequency;
    QueryPerformanceCounter(&end);
    QueryPerformanceFrequency(&frequency);
    return 1000.0 * (end.QuadPart - start.QuadPart) / frequency.QuadPart;
}

static uint64_t private_bytes(void) {
    PROCESS_MEMORY_COUNTERS_EX p = {.cb = sizeof p};
    REQUIRE(GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&p, sizeof p));
    return p.PrivateUsage;
}

static void banks_allocate(unsigned count, VkDescriptorPool *pool, VkDescriptorSet *sets) {
    VkDescriptorPoolSize size[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, BANK_KINDS * BANK_IMAGES * count},
        {VK_DESCRIPTOR_TYPE_SAMPLER, BANK_SAMPLERS * count},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count},
    };
    VkDescriptorPoolCreateInfo create = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = count, .poolSizeCount = 3, .pPoolSizes = size};
    VK(vkCreateDescriptorPool(device, &create, NULL, pool));
    VkDescriptorSetLayout layouts[BASE_BANKS];
    REQUIRE(count <= BASE_BANKS);
    for (unsigned i = 0; i < count; ++i) layouts[i] = layout[0];
    VkDescriptorSetAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = *pool, .descriptorSetCount = count, .pSetLayouts = layouts};
    VK(vkAllocateDescriptorSets(device, &info, sets));
}

static void fill_bank(VkDescriptorSet set, unsigned kinds, VkImageView view, VkSampler sampler) {
    static VkDescriptorImageInfo images[BANK_IMAGES], samplers[BANK_SAMPLERS];
    VkWriteDescriptorSet writes[BANK_KINDS + 1];
    for (unsigned i = 0; i < BANK_IMAGES; ++i) images[i] = (VkDescriptorImageInfo){0, view, VK_IMAGE_LAYOUT_GENERAL};
    for (unsigned i = 0; i < BANK_SAMPLERS; ++i) samplers[i].sampler = sampler;
    for (unsigned i = 0; i < kinds; ++i) writes[i] = (VkWriteDescriptorSet){
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .dstBinding = i,
        .descriptorCount = BANK_IMAGES, .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, .pImageInfo = images};
    writes[kinds] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .dstSet = set, .dstBinding = BANK_KINDS, .descriptorCount = BANK_SAMPLERS,
        .descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER, .pImageInfo = samplers};
    vkUpdateDescriptorSets(device, kinds + 1, writes, 0, NULL);
}

int main(void) {
    REQUIRE(device_open());
    VkDescriptorSetLayoutBinding b[BANK_KINDS + 2];
    VkDescriptorBindingFlags f[BANK_KINDS + 2] = {0};
    for (unsigned i = 0; i <= BANK_KINDS; ++i) {
        b[i] = (VkDescriptorSetLayoutBinding){i, i < BANK_KINDS ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLER,
            i < BANK_KINDS ? BANK_IMAGES : BANK_SAMPLERS, VK_SHADER_STAGE_ALL, NULL};
        f[i] = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT |
            VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    }
    b[BANK_KINDS + 1] = (VkDescriptorSetLayoutBinding){BANK_KINDS + 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1,
        VK_SHADER_STAGE_ALL, NULL};
    create_layout(0, b, BANK_KINDS + 2, f);
    VkDescriptorPool base, spares[SPARE_BANKS];
    VkDescriptorSet regular[BASE_BANKS], set[SPARE_BANKS];
    VkCommandBuffer cb = begin();
    Image image = make_image(cb, 1, red, red);
    Job upload = submit(cb, NULL);
    finish(&upload);
    VkSampler sampler = make_sampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    uint64_t before_base = private_bytes();
    banks_allocate(BASE_BANKS, &base, regular);
    uint64_t after_base = private_bytes();
    printf("Base banks %u×%u descriptors: private added %llu bytes\n",
        BASE_BANKS, BANK_KINDS * BANK_IMAGES + BANK_SAMPLERS + 1, (unsigned long long)(after_base - before_base));
    for (unsigned i = 0; i < SPARE_BANKS; ++i) {
        const uint64_t old = private_bytes();
        LARGE_INTEGER t;
        QueryPerformanceCounter(&t);
        banks_allocate(1, &spares[i], &set[i]);
        const double allocation = elapsed_ms(t);
        uint64_t created = private_bytes();
        QueryPerformanceCounter(&t);
        fill_bank(set[i], i & 1 ? 4 : 2, image.view, sampler);
        printf("Spare %u: allocate %.3f ms +%lld bytes, initialize %u image kinds %.3f ms +%lld bytes\n",
            i + 1, allocation, (long long)(created - old), i & 1 ? 4 : 2,
            elapsed_ms(t), (long long)(private_bytes() - created));
    }
    const uint64_t with_spares = private_bytes();
    for (unsigned i = 0; i < SPARE_BANKS; ++i) vkDestroyDescriptorPool(device, spares[i], NULL);
    printf("Four additional banks retained %lld bytes, released %lld bytes\n",
        (long long)(with_spares - after_base), (long long)(with_spares - private_bytes()));
    vkDestroyDescriptorPool(device, base, NULL);
    vkDestroyDescriptorSetLayout(device, layout[0], NULL);
    vkDestroySampler(device, sampler, NULL);
    image_close(image);
    vkDestroyCommandPool(device, commands, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}
