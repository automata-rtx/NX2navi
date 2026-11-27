#include <stdio.h>
#include <stdlib.h>
#include <vulkan/vulkan.h>

enum { kinds = 16, textures = 32768, samplers = 4096, max_sets = 8 };

static void require(VkResult result, const char *operation) {
    if (result != VK_SUCCESS) {
        fprintf(stderr, "%s returned %d\n", operation, result);
        exit(1);
    }
}

static VkResult alloc(VkDevice device, VkDescriptorSetLayout layout, uint32_t count, VkDescriptorPool *pool) {
    VkDescriptorPoolSize sizes[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kinds * textures * count},
        {VK_DESCRIPTOR_TYPE_SAMPLER, samplers * count},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, count},
    };
    VkDescriptorPoolCreateInfo create = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = count,
        .poolSizeCount = 3, .pPoolSizes = sizes};
    VkResult result = vkCreateDescriptorPool(device, &create, NULL, pool);
    if (result != VK_SUCCESS) return result;
    VkDescriptorSetLayout layouts[max_sets];
    for (uint32_t i = 0; i < count; ++i) layouts[i] = layout;
    VkDescriptorSetAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = *pool, .descriptorSetCount = count, .pSetLayouts = layouts};
    VkDescriptorSet sets[max_sets];
    result = vkAllocateDescriptorSets(device, &info, sets);
    if (result != VK_SUCCESS) {
        vkDestroyDescriptorPool(device, *pool, NULL);
        *pool = VK_NULL_HANDLE;
    }
    return result;
}

int main(void) {
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VkInstance instance;
    require(vkCreateInstance(&create, NULL, &instance), "create instance");
    VkPhysicalDevice physical[16];
    uint32_t count = 16;
    require(vkEnumeratePhysicalDevices(instance, &count, physical), "enumerate physical devices");
    VkPhysicalDevice selected = VK_NULL_HANDLE;
    VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
    VkPhysicalDeviceDescriptorIndexingProperties limits = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES};
    props.pNext = &limits;
    for (uint32_t i = 0; i < count && !selected; ++i) {
        vkGetPhysicalDeviceProperties2(physical[i], &props);
        if (props.properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) selected = physical[i];
    }
    if (!selected) return 2;
    printf("%s, descriptors in all update-after-bind pools %u, sampled images per set %u\n",
        props.properties.deviceName, limits.maxUpdateAfterBindDescriptorsInAllPools,
        limits.maxDescriptorSetUpdateAfterBindSampledImages);
    VkPhysicalDeviceVulkan12Features vulkan12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
    VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &vulkan12};
    vkGetPhysicalDeviceFeatures2(selected, &features);
    if (!vulkan12.descriptorBindingSampledImageUpdateAfterBind || !vulkan12.descriptorBindingPartiallyBound ||
        !vulkan12.descriptorBindingUpdateUnusedWhilePending) return 3;
    float priority = 1.0f;
    VkDeviceQueueCreateInfo queue = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &features,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue};
    VkDevice device;
    require(vkCreateDevice(selected, &device_info, NULL, &device), "create device");

    VkDescriptorSetLayoutBinding bindings[kinds + 2];
    VkDescriptorBindingFlags flags[kinds + 2];
    for (uint32_t k = 0; k < kinds + 2; ++k) {
        bindings[k] = (VkDescriptorSetLayoutBinding){.binding = k, .stageFlags = VK_SHADER_STAGE_ALL,
            .descriptorType = k < kinds ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE :
                k == kinds ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
            .descriptorCount = k < kinds ? textures : k == kinds ? samplers : 1};
        flags[k] = k <= kinds ? VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT |
            VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT : 0;
    }
    VkDescriptorSetLayoutBindingFlagsCreateInfo binding_flags = {
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO,
        .bindingCount = kinds + 2, .pBindingFlags = flags};
    VkDescriptorSetLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = &binding_flags, .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT,
        .bindingCount = kinds + 2, .pBindings = bindings};
    VkDescriptorSetLayout layout;
    require(vkCreateDescriptorSetLayout(device, &layout_info, NULL, &layout), "create production-shaped layout");

    VkDescriptorPool pools[max_sets] = {0};
    for (uint32_t n = 8; n >= 5; --n) {
        VkResult result = alloc(device, layout, n, &pools[0]);
        printf("%u tables within one pool: %d\n", n, result);
        if (result == VK_SUCCESS) vkDestroyDescriptorPool(device, pools[0], NULL);
    }
    require(alloc(device, layout, 4, &pools[0]), "allocate regular four");
    for (unsigned i = 1; i < max_sets - 3; ++i) {
        VkResult result = alloc(device, layout, 1, &pools[i]);
        printf("%u total tables with one extra pool allocated: %d\n", 4 + i, result);
        if (result != VK_SUCCESS) break;
    }
    for (unsigned i = 0; i < max_sets; ++i) if (pools[i]) vkDestroyDescriptorPool(device, pools[i], NULL);
    vkDestroyDescriptorSetLayout(device, layout, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}
