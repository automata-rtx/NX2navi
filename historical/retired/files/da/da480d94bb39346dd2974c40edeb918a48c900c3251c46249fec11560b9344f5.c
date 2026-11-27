#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include <vulkan/vulkan.h>
#include "arena.h"

#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "%d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define VK(x) do { VkResult result = (x); if (result != VK_SUCCESS) { \
    fprintf(stderr, "%d: %s returned %d\n", __LINE__, #x, result); exit(1); } } while (0)

enum { COMPUTE_SAMPLES = 3, DISPATCHES = 7, IMAGE_BINDINGS = 3 };
static VkInstance instance;
static VkPhysicalDevice physical;
static VkDevice device;
static VkQueue queue;
static VkCommandPool commands;
static VkPhysicalDeviceMemoryProperties memory_properties;
static VkDeviceSize storage_alignment;
static VkDescriptorSetLayout layout[4];
static VkDescriptorPool descriptor_pool;
static VkDescriptorSet output_set, remap_set, stable_set, control_set[2];
static VkPipelineLayout pipeline_layout;
static VkPipeline direct_pipeline, remap_pipeline;
static VkDeviceMemory shared_memory;
static VkBuffer shared_buffer;
static uint8_t *shared;
static VkDeviceSize root_stride, marks_stride, output_stride, pages_at, marks_at, output_at;
static DescriptorArena arena;
static ArenaRoot roots[ARENA_ROOTS];

typedef struct {
    VkImage image;
    VkDeviceMemory memory;
    VkImageView view;
} Image;

typedef struct {
    VkCommandBuffer cmd;
    VkFence fence;
    ArenaRoot *root;
} Job;

static const float black[4] = {0, 0, 0, 1}, red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
static const float blue[4] = {0, 0, 1, 1}, yellow[4] = {1, 1, 0, 1}, magenta[4] = {1, 0, 1, 1};

static VkDeviceSize aligned(VkDeviceSize value) {
    return (value + storage_alignment - 1) / storage_alignment * storage_alignment;
}

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags wanted) {
    for (uint32_t i = 0; i < memory_properties.memoryTypeCount; ++i)
        if ((bits & (1u << i)) && (memory_properties.memoryTypes[i].propertyFlags & wanted) == wanted) return i;
    fprintf(stderr, "No suitable memory type for %u\n", wanted);
    exit(2);
}

static int device_open(void) {
    VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
        .pApplicationName = "Immutable named texture probe", .apiVersion = VK_API_VERSION_1_2};
    VkInstanceCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
    VK(vkCreateInstance(&ci, NULL, &instance));
    uint32_t count = 0;
    VK(vkEnumeratePhysicalDevices(instance, &count, NULL));
    VkPhysicalDevice *devices = calloc(count, sizeof *devices);
    REQUIRE(devices || !count);
    VK(vkEnumeratePhysicalDevices(instance, &count, devices));
    const uint32_t images = TABLE_IMAGE_CELLS * 2;
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceVulkan12Properties indexing = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES};
        VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &indexing};
        vkGetPhysicalDeviceProperties2(devices[i], &props);
        VkPhysicalDeviceVulkan12Features f12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
        VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &f12};
        vkGetPhysicalDeviceFeatures2(devices[i], &features);
        printf("%s Vulkan %u.%u: UAB=%u unusedPending=%u partiallyBound=%u nonUniform=%u "
               "images stage/set=%u/%u samplers stage/set=%u/%u pool=%u\n", props.properties.deviceName,
               VK_API_VERSION_MAJOR(props.properties.apiVersion), VK_API_VERSION_MINOR(props.properties.apiVersion),
               f12.descriptorBindingSampledImageUpdateAfterBind, f12.descriptorBindingUpdateUnusedWhilePending,
               f12.descriptorBindingPartiallyBound, f12.shaderSampledImageArrayNonUniformIndexing,
               indexing.maxPerStageDescriptorUpdateAfterBindSampledImages, indexing.maxDescriptorSetUpdateAfterBindSampledImages,
               indexing.maxPerStageDescriptorUpdateAfterBindSamplers, indexing.maxDescriptorSetUpdateAfterBindSamplers,
               indexing.maxUpdateAfterBindDescriptorsInAllPools);
        if (props.properties.apiVersion < VK_API_VERSION_1_2 || !f12.descriptorBindingSampledImageUpdateAfterBind ||
            !f12.descriptorBindingUpdateUnusedWhilePending || !f12.descriptorBindingPartiallyBound ||
            !f12.shaderSampledImageArrayNonUniformIndexing || !features.features.shaderSampledImageArrayDynamicIndexing ||
            indexing.maxPerStageDescriptorUpdateAfterBindSampledImages < images ||
            indexing.maxDescriptorSetUpdateAfterBindSampledImages < images ||
            indexing.maxPerStageDescriptorUpdateAfterBindSamplers < TABLE_SAMPLER_CELLS ||
            indexing.maxDescriptorSetUpdateAfterBindSamplers < TABLE_SAMPLER_CELLS ||
            indexing.maxPerStageUpdateAfterBindResources < images + TABLE_SAMPLER_CELLS + 4 ||
            indexing.maxUpdateAfterBindDescriptorsInAllPools < 3 * (images + TABLE_SAMPLER_CELLS) + 4 ||
            props.properties.limits.maxBoundDescriptorSets < 4) continue;
        uint32_t families = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, NULL);
        VkQueueFamilyProperties *queues = calloc(families, sizeof *queues);
        REQUIRE(queues || !families);
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, queues);
        uint32_t family = 0;
        const VkQueueFlags needed = VK_QUEUE_COMPUTE_BIT;
        while (family < families && (queues[family].queueFlags & needed) != needed) ++family;
        free(queues);
        if (family == families) continue;
        float priority = 1.0f;
        VkDeviceQueueCreateInfo q = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
            .queueCount = 1, .pQueuePriorities = &priority};
        VkPhysicalDeviceVulkan12Features requested12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES,
            .descriptorBindingSampledImageUpdateAfterBind = VK_TRUE, .descriptorBindingUpdateUnusedWhilePending = VK_TRUE,
            .descriptorBindingPartiallyBound = VK_TRUE, .shaderSampledImageArrayNonUniformIndexing = VK_TRUE};
        VkPhysicalDeviceFeatures requested = {.shaderSampledImageArrayDynamicIndexing = VK_TRUE};
        VkDeviceCreateInfo d = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &requested12,
            .queueCreateInfoCount = 1, .pQueueCreateInfos = &q, .pEnabledFeatures = &requested};
        VK(vkCreateDevice(devices[i], &d, NULL, &device));
        physical = devices[i];
        vkGetDeviceQueue(device, family, 0, &queue);
        vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
        storage_alignment = props.properties.limits.minStorageBufferOffsetAlignment;
        VkCommandPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
        VK(vkCreateCommandPool(device, &pool, NULL, &commands));
        break;
    }
    free(devices);
    if (physical) return 1;
    fprintf(stderr, "No adapter can run the production-size immutable descriptor fixture\n");
    return 0;
}

static VkCommandBuffer begin(void) {
    VkCommandBuffer cb;
    VkCommandBufferAllocateInfo allocate = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = commands, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VK(vkAllocateCommandBuffers(device, &allocate, &cb));
    VkCommandBufferBeginInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(cb, &info));
    return cb;
}

static Job submit(VkCommandBuffer cb, ArenaRoot *root) {
    VK(vkEndCommandBuffer(cb));
    Job job = {.cmd = cb, .root = root};
    VkFenceCreateInfo create = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    VK(vkCreateFence(device, &create, NULL, &job.fence));
    REQUIRE(!root || arena_root_hold(root));
    VkSubmitInfo s = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb};
    VK(vkQueueSubmit(queue, 1, &s, job.fence));
    return job;
}

static void finish(Job *job) {
    VK(vkWaitForFences(device, 1, &job->fence, VK_TRUE, UINT64_C(10000000000)));
    if (job->root) arena_root_drop(&arena, job->root);
    vkDestroyFence(device, job->fence, NULL);
    vkFreeCommandBuffers(device, commands, 1, &job->cmd);
    *job = (Job){0};
}

static VkDeviceMemory allocate(VkMemoryRequirements req, VkMemoryPropertyFlags flags) {
    VkMemoryAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = memory_type(req.memoryTypeBits, flags)};
    VkDeviceMemory memory;
    VK(vkAllocateMemory(device, &a, NULL, &memory));
    return memory;
}

static void buffer_open(void) {
    root_stride = aligned(TABLE_ROOTS * sizeof(uint32_t));
    marks_stride = aligned(TABLE_MARKS * sizeof(uint32_t));
    output_stride = aligned(COMPUTE_SAMPLES * 4 * sizeof(float));
    pages_at = ARENA_ROOTS * root_stride;
    marks_at = pages_at + aligned(ARENA_PAGES * TABLE_PAGE_SIZE * sizeof(uint32_t));
    output_at = marks_at + ARENA_ROOTS * marks_stride;
    VkDeviceSize bytes = output_at + DISPATCHES * output_stride;
    VkBufferCreateInfo create = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
    VK(vkCreateBuffer(device, &create, NULL, &shared_buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, shared_buffer, &req);
    shared_memory = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VK(vkBindBufferMemory(device, shared_buffer, shared_memory, 0));
    VK(vkMapMemory(device, shared_memory, 0, bytes, 0, (void **)&shared));
    memset(shared, 0, (size_t)bytes);
    arena.values = (uint32_t *)(shared + pages_at);
    for (unsigned i = 0; i < ARENA_ROOTS; ++i) roots[i].index = (uint32_t *)(shared + root_stride * i);
}

static void create_layout(unsigned index, const VkDescriptorSetLayoutBinding *bindings, uint32_t count,
                          const VkDescriptorBindingFlags *flags) {
    VkDescriptorSetLayoutBindingFlagsCreateInfo binding_flags = {.sType =
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, .bindingCount = count, .pBindingFlags = flags};
    VkDescriptorSetLayoutCreateInfo create = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .pNext = flags ? &binding_flags : NULL, .bindingCount = count, .pBindings = bindings,
        .flags = flags ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT : 0};
    VK(vkCreateDescriptorSetLayout(device, &create, NULL, &layout[index]));
}

static VkDescriptorSet set_allocate(unsigned index) {
    VkDescriptorSet set;
    VkDescriptorSetAllocateInfo a = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
        .descriptorPool = descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &layout[index]};
    VK(vkAllocateDescriptorSets(device, &a, &set));
    return set;
}

static void write_buffer(VkDescriptorSet set, unsigned binding, VkDescriptorType type,
                         VkDeviceSize offset, VkDeviceSize bytes) {
    VkDescriptorBufferInfo info = {shared_buffer, offset, bytes};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = binding, .descriptorCount = 1, .descriptorType = type, .pBufferInfo = &info};
    vkUpdateDescriptorSets(device, 1, &w, 0, NULL);
}

static void descriptors_open(void) {
    const VkShaderStageFlags compute = VK_SHADER_STAGE_COMPUTE_BIT;
    const VkDescriptorType dynamic = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER_DYNAMIC;
    const VkDescriptorSetLayoutBinding out = {0, dynamic, 1, compute, NULL};
    create_layout(0, &out, 1, NULL);
    create_layout(1, NULL, 0, NULL);
    const VkDescriptorSetLayoutBinding physical_bindings[] = {
        {2, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, TABLE_IMAGE_CELLS, compute, NULL},
        {3, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, TABLE_IMAGE_CELLS, compute, NULL},
        {16, VK_DESCRIPTOR_TYPE_SAMPLER, TABLE_SAMPLER_CELLS, compute, NULL}
    };
    const VkDescriptorBindingFlags binding_flags = VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT |
        VK_DESCRIPTOR_BINDING_UPDATE_UNUSED_WHILE_PENDING_BIT | VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT;
    const VkDescriptorBindingFlags flags[] = {binding_flags, binding_flags, binding_flags};
    create_layout(2, physical_bindings, IMAGE_BINDINGS, flags);
    const VkDescriptorSetLayoutBinding remaps[] = {
        {0, dynamic, 1, compute, NULL}, {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, compute, NULL}, {2, dynamic, 1, compute, NULL}
    };
    create_layout(3, remaps, 3, NULL);
    VkDescriptorPoolSize types[] = {
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 6 * TABLE_IMAGE_CELLS},
        {VK_DESCRIPTOR_TYPE_SAMPLER, 3 * TABLE_SAMPLER_CELLS},
        {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}, {dynamic, 3}
    };
    VkDescriptorPoolCreateInfo pool = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT, .maxSets = 5,
        .poolSizeCount = 4, .pPoolSizes = types};
    VK(vkCreateDescriptorPool(device, &pool, NULL, &descriptor_pool));
    output_set = set_allocate(0);
    stable_set = set_allocate(2);
    control_set[0] = set_allocate(2);
    control_set[1] = set_allocate(2);
    remap_set = set_allocate(3);
    write_buffer(output_set, 0, dynamic, output_at, COMPUTE_SAMPLES * 4 * sizeof(float));
    write_buffer(remap_set, 0, dynamic, 0, TABLE_ROOTS * sizeof(uint32_t));
    write_buffer(remap_set, 1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, pages_at, ARENA_PAGES * TABLE_PAGE_SIZE * sizeof(uint32_t));
    write_buffer(remap_set, 2, dynamic, marks_at, TABLE_MARKS * sizeof(uint32_t));
    VkPushConstantRange constants = {.stageFlags = compute, .size = 5 * sizeof(uint32_t)};
    VkPipelineLayoutCreateInfo p = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 4,
        .pSetLayouts = layout, .pushConstantRangeCount = 1, .pPushConstantRanges = &constants};
    VK(vkCreatePipelineLayout(device, &p, NULL, &pipeline_layout));
}

static Image make_image(VkCommandBuffer cb, unsigned layers, const float *first, const float *last) {
    Image image = {0};
    VkImageCreateInfo create = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {2, 1, 1},
        .mipLevels = 1, .arrayLayers = layers, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
    VK(vkCreateImage(device, &create, NULL, &image.image));
    VkMemoryRequirements req;
    vkGetImageMemoryRequirements(device, image.image, &req);
    image.memory = allocate(req, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    VK(vkBindImageMemory(device, image.image, image.memory, 0));
    const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, layers};
    VkImageViewCreateInfo view = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image.image,
        .viewType = layers == 1 ? VK_IMAGE_VIEW_TYPE_2D : VK_IMAGE_VIEW_TYPE_2D_ARRAY, .format = create.format,
        .subresourceRange = all};
    VK(vkCreateImageView(device, &view, NULL, &image.view));
    VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image.image, .subresourceRange = all};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    for (unsigned layer = 0; layer < layers; ++layer) {
        VkClearColorValue color;
        memcpy(color.float32, layer == 0 ? first : last, sizeof color.float32);
        VkImageSubresourceRange subresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, layer, 1};
        vkCmdClearColorImage(cb, image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &subresource);
    }
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
    b.oldLayout = b.newLayout;
    b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    return image;
}

static void image_close(Image image) {
    vkDestroyImageView(device, image.view, NULL);
    vkDestroyImage(device, image.image, NULL);
    vkFreeMemory(device, image.memory, NULL);
}

static VkSampler make_sampler(VkSamplerAddressMode address) {
    VkSamplerCreateInfo create = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
        .addressModeU = address, .addressModeV = address, .addressModeW = address,
        .borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_BLACK};
    VkSampler sampler;
    VK(vkCreateSampler(device, &create, NULL, &sampler));
    return sampler;
}

static void write_slot(VkDescriptorSet set, unsigned family, unsigned slot, VkImageView view, VkSampler sampler) {
    const unsigned bindings[] = {2, 3, 16};
    const VkDescriptorImageInfo info = {.sampler = sampler, .imageView = view,
        .imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
        .dstBinding = bindings[family], .dstArrayElement = slot, .descriptorCount = 1, .pImageInfo = &info,
        .descriptorType = family == 2 ? VK_DESCRIPTOR_TYPE_SAMPLER : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE};
    vkUpdateDescriptorSets(device, 1, &w, 0, NULL);
}

static unsigned stable_slot(unsigned family, uint64_t owner, VkImageView view, VkSampler sampler) {
    unsigned existing = arena_slot_find(&arena, family, owner);
    if (existing) return existing;
    unsigned slot = arena_slot_admit(&arena, family, owner);
    if (slot) write_slot(stable_set, family, slot, view, sampler);
    return slot;
}

static VkPipeline load_pipeline(const char *path) {
    FILE *file = fopen(path, "rb");
    REQUIRE(file);
    REQUIRE(!fseek(file, 0, SEEK_END));
    long bytes = ftell(file);
    REQUIRE(bytes > 0 && !(bytes % 4));
    REQUIRE(!fseek(file, 0, SEEK_SET));
    uint32_t *code = malloc((size_t)bytes);
    REQUIRE(code && fread(code, 1, (size_t)bytes, file) == (size_t)bytes);
    fclose(file);
    VkShaderModuleCreateInfo module = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = (size_t)bytes, .pCode = code};
    VkShaderModule shader;
    VK(vkCreateShaderModule(device, &module, NULL, &shader));
    free(code);
    VkComputePipelineCreateInfo p = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pipeline_layout,
        .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
            .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = shader, .pName = "main"}};
    VkPipeline pipeline;
    VK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &p, NULL, &pipeline));
    vkDestroyShaderModule(device, shader, NULL);
    return pipeline;
}

static Job dispatch(unsigned output, unsigned cut, VkDescriptorSet set, VkEvent wait) {
    VkCommandBuffer cb = begin();
    if (wait) vkCmdWaitEvents(cb, 1, &wait, VK_PIPELINE_STAGE_HOST_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
        0, NULL, 0, NULL, 0, NULL);
    const int indirect = set == stable_set;
    vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_COMPUTE, indirect ? remap_pipeline : direct_pipeline);
    uint32_t offset = (uint32_t)(output_stride * output);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, 1, &output_set, 1, &offset);
    vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 2, 1, &set, 0, NULL);
    if (indirect) {
        uint32_t ranges[] = {(uint32_t)(root_stride * cut), (uint32_t)(marks_stride * cut)};
        vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 3, 1, &remap_set, 2, ranges);
    }
    const uint32_t lookups[] = {63, 64, 63, 7, 8};
    vkCmdPushConstants(cb, pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof lookups, lookups);
    vkCmdDispatch(cb, 1, 1, 1);
    VkMemoryBarrier host_read = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
        1, &host_read, 0, NULL, 0, NULL);
    return submit(cb, indirect ? roots + cut : NULL);
}

static void check_colors(unsigned output, const float *first, const float *second, const float *array) {
    const float *value = (const float *)(shared + output_at + output * output_stride);
    const float *expected[] = {first, second, array};
    for (unsigned i = 0; i < COMPUTE_SAMPLES; ++i) {
        const float *actual = value + i * 4;
        if (memcmp(actual, expected[i], sizeof red)) {
            fprintf(stderr, "Output %u sample %u: got {%g,%g,%g,%g}, wanted {%g,%g,%g,%g}\n", output, i,
                actual[0], actual[1], actual[2], actual[3],
                expected[i][0], expected[i][1], expected[i][2], expected[i][3]);
            exit(1);
        }
    }
}

static void check_marks(unsigned cut) {
    const uint32_t *marks = (const uint32_t *)(shared + marks_at + cut * marks_stride);
    for (unsigned i = 0; i < TABLE_MARKS; ++i)
        REQUIRE(marks[i] == (uint32_t)(i == 63 || i == 64 || i == TABLE_IMAGE_CELLS + 63));
}

static void direct(unsigned cut, Image a, Image b, Image array, VkSampler main_sampler, VkSampler other_sampler) {
    write_slot(control_set[cut], 0, 63, a.view, VK_NULL_HANDLE);
    write_slot(control_set[cut], 0, 64, b.view, VK_NULL_HANDLE);
    write_slot(control_set[cut], 1, 63, array.view, VK_NULL_HANDLE);
    write_slot(control_set[cut], 2, 7, VK_NULL_HANDLE, main_sampler);
    write_slot(control_set[cut], 2, 8, VK_NULL_HANDLE, other_sampler);
}

static void check_arena_pressure(void) {
    uint32_t values[ARENA_PAGES * TABLE_PAGE_SIZE] = {0};
    uint32_t first[TABLE_ROOTS], second[TABLE_ROOTS];
    DescriptorArena small = {.values = values};
    ArenaRoot old = {.index = first}, next = {.index = second};
    REQUIRE(arena_root_clone(&small, &old, NULL));
    for (unsigned i = 1; i < ARENA_SLOTS; ++i) {
        unsigned slot = arena_slot_admit(&small, 0, i);
        REQUIRE(slot == i && arena_patch(&small, &old, 0, i * TABLE_PAGE_SIZE, slot));
    }
    for (unsigned i = 1; i <= ARENA_PAGES - ARENA_SLOTS; ++i)
        REQUIRE(arena_patch(&small, &old, 1, i * TABLE_PAGE_SIZE, arena_slot_admit(&small, 1, i)));
    REQUIRE(arena_root_hold(&old));
    REQUIRE(arena_root_clone(&small, &next, &old));
    REQUIRE(!arena_slot_admit(&small, 0, 100));
    REQUIRE(!arena_patch(&small, &next, 0, TABLE_PAGE_SIZE, 2));
    REQUIRE(first[1] == second[1] && values[second[1]] == 1);
    arena_root_drop(&small, &next); // An exhausted new cut keeps the previous cut intact.
    arena_root_drop(&small, &old);
    REQUIRE(!arena_slot_retire(&small, 0, 1));
    REQUIRE(!arena_patch(&small, &old, 0, TABLE_PAGE_SIZE, 2));
    arena_root_drop(&small, &old);
    REQUIRE(arena_slot_retire(&small, 0, 1));
    REQUIRE(arena_slot_admit(&small, 0, 100) == 1);
}

int main(int argc, char **argv) {
    check_arena_pressure();
    REQUIRE(argc == 3 || (argc == 2 && !strcmp(argv[1], "--capabilities")));
    if (!device_open()) {
        vkDestroyInstance(instance, NULL);
        return 2;
    }
    if (argc == 2) {
        vkDestroyCommandPool(device, commands, NULL);
        vkDestroyDevice(device, NULL);
        vkDestroyInstance(instance, NULL);
        return 0;
    }
    buffer_open();
    descriptors_open();
    direct_pipeline = load_pipeline(argv[1]);
    remap_pipeline = load_pipeline(argv[2]);
    VkCommandBuffer init = begin();
    Image old_image = make_image(init, 1, red, red);
    Image other_image = make_image(init, 1, yellow, yellow);
    Image old_array = make_image(init, 2, red, green);
    Image standin = make_image(init, 1, black, black);
    Image standin_array = make_image(init, 2, black, black);
    Job ready = submit(init, NULL);
    finish(&ready);
    VkSampler repeat = make_sampler(VK_SAMPLER_ADDRESS_MODE_REPEAT);
    VkSampler border = make_sampler(VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER);
    write_slot(stable_set, 0, 0, standin.view, VK_NULL_HANDLE);
    write_slot(stable_set, 1, 0, standin_array.view, VK_NULL_HANDLE);
    write_slot(stable_set, 2, 0, VK_NULL_HANDLE, repeat);
    REQUIRE(arena_root_clone(&arena, &roots[0], NULL));
    unsigned red_slot = stable_slot(0, 101, old_image.view, VK_NULL_HANDLE);
    unsigned other_slot = stable_slot(0, 102, other_image.view, VK_NULL_HANDLE);
    unsigned old_array_slot = stable_slot(1, 201, old_array.view, VK_NULL_HANDLE);
    unsigned repeat_slot = stable_slot(2, 301, VK_NULL_HANDLE, repeat);
    REQUIRE(red_slot && other_slot && old_array_slot && repeat_slot);
    REQUIRE(arena_patch(&arena, &roots[0], 0, 63, red_slot));
    REQUIRE(arena_patch(&arena, &roots[0], 0, 64, other_slot));
    REQUIRE(arena_patch(&arena, &roots[0], 1, 63, old_array_slot));
    REQUIRE(arena_patch(&arena, &roots[0], 2, 7, repeat_slot));
    REQUIRE(arena_patch(&arena, &roots[0], 2, 8, repeat_slot));
    direct(0, old_image, other_image, old_array, repeat, repeat);
    Job old_oracle = dispatch(0, 0, control_set[0], VK_NULL_HANDLE);
    finish(&old_oracle);
    check_colors(0, red, yellow, green);

    // Leave the old cut in flight while a late producer records new image contents and a sampler changes.
    VkEventCreateInfo event_info = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
    VkEvent gate;
    VK(vkCreateEvent(device, &event_info, NULL, &gate));
    Job old = dispatch(1, 0, stable_set, gate);
    REQUIRE(vkGetFenceStatus(device, old.fence) == VK_NOT_READY);
    VkCommandBuffer late = begin();
    Image new_image = make_image(late, 1, blue, blue);
    Image new_array = make_image(late, 2, green, magenta);
    Job producer = submit(late, NULL);

    REQUIRE(arena_root_clone(&arena, &roots[1], &roots[0]));
    const uint32_t adjacent_page = roots[0].index[1];
    const unsigned old_page = roots[0].index[0];
    unsigned blue_slot = stable_slot(0, 103, new_image.view, VK_NULL_HANDLE);
    unsigned new_array_slot = stable_slot(1, 202, new_array.view, VK_NULL_HANDLE);
    unsigned border_slot = stable_slot(2, 302, VK_NULL_HANDLE, border);
    REQUIRE(blue_slot && blue_slot != red_slot && new_array_slot && new_array_slot != old_array_slot &&
        border_slot && border_slot != repeat_slot);
    REQUIRE(arena_patch(&arena, &roots[1], 0, 63, blue_slot));
    REQUIRE(arena_patch(&arena, &roots[1], 1, 63, new_array_slot));
    REQUIRE(arena_patch(&arena, &roots[1], 2, 7, border_slot));
    REQUIRE(roots[1].index[1] == adjacent_page && roots[1].index[0] != old_page);
    REQUIRE(arena.values[old_page + 63] == red_slot);
    arena_root_drop(&arena, &roots[0]); // Authored table advances. The old fence still owns its cut.
    REQUIRE(!arena_slot_retire(&arena, 0, 101));
    REQUIRE(!arena_slot_retire(&arena, 1, 201));
    REQUIRE(!arena_patch(&arena, &roots[0], 0, 63, blue_slot));
    direct(1, new_image, other_image, new_array, border, repeat);
    VK(vkSetEvent(device, gate));
    Job next_oracle = dispatch(2, 0, control_set[1], VK_NULL_HANDLE);
    Job next = dispatch(3, 1, stable_set, VK_NULL_HANDLE);
    finish(&old);
    finish(&producer);
    finish(&next_oracle);
    finish(&next);
    vkDestroyEvent(device, gate, NULL);
    check_colors(1, red, yellow, green);
    check_colors(2, black, yellow, magenta);
    check_colors(3, black, yellow, magenta);
    check_marks(0);
    check_marks(1);
    REQUIRE(!memcmp(shared + output_at, shared + output_at + output_stride, 3 * sizeof red));
    REQUIRE(!memcmp(shared + output_at + 2 * output_stride, shared + output_at + 3 * output_stride, 3 * sizeof red));

    REQUIRE(arena_slot_retire(&arena, 0, 101));
    REQUIRE(arena_slot_retire(&arena, 1, 201));
    image_close(old_image);
    image_close(old_array);
    // Recycle the freed slot for a live owner, then run both the historical successor and the new cut.
    unsigned recycled = stable_slot(0, 104, standin.view, VK_NULL_HANDLE);
    REQUIRE(recycled == red_slot);
    REQUIRE(arena_root_clone(&arena, &roots[0], &roots[1]));
    memset(shared + marks_at, 0, TABLE_MARKS * sizeof(uint32_t));
    REQUIRE(arena_patch(&arena, &roots[0], 0, 64, recycled));
    REQUIRE(arena_patch(&arena, &roots[0], 1, 63, 0)); // Typed default, still marks the authored cell.
    Job prior_again = dispatch(4, 1, stable_set, VK_NULL_HANDLE);
    Job rollover = dispatch(5, 0, stable_set, VK_NULL_HANDLE);
    finish(&prior_again);
    finish(&rollover);
    check_colors(4, black, yellow, magenta);
    check_colors(5, black, black, black);
    check_marks(0);
    check_marks(1);
    REQUIRE(arena.descriptor_installs == 8 && arena.page_copies == 9 && arena.root_copies == 3);
    // An unadmitted physical owner can still be drawn using the unchanged, independently owned direct bank.
    for (unsigned i = 0; i < ARENA_SLOTS; ++i) {
        if (!arena_slot_admit(&arena, 0, 1000 + i)) break;
    }
    REQUIRE(!stable_slot(0, 2000, new_image.view, VK_NULL_HANDLE));
    Job fallback = dispatch(6, 0, control_set[1], VK_NULL_HANDLE);
    finish(&fallback);
    check_colors(6, black, yellow, magenta);
    printf("PASS: exact historical colors and logical marks, late image writes, sampler replacement, "
           "page rollover, retirement and direct capacity fallback. 8 physical installs, %" PRIu64
           " page copies, %" PRIu64 " root copies before artificial exhaustion\n", arena.page_copies, arena.root_copies);

    arena_root_drop(&arena, &roots[0]);
    arena_root_drop(&arena, &roots[1]);
    vkDestroyPipeline(device, direct_pipeline, NULL);
    vkDestroyPipeline(device, remap_pipeline, NULL);
    vkDestroyPipelineLayout(device, pipeline_layout, NULL);
    vkDestroyDescriptorPool(device, descriptor_pool, NULL);
    for (unsigned i = 0; i < 4; ++i) vkDestroyDescriptorSetLayout(device, layout[i], NULL);
    vkDestroySampler(device, repeat, NULL);
    vkDestroySampler(device, border, NULL);
    image_close(other_image);
    image_close(new_image);
    image_close(new_array);
    image_close(standin);
    image_close(standin_array);
    vkUnmapMemory(device, shared_memory);
    vkDestroyBuffer(device, shared_buffer, NULL);
    vkFreeMemory(device, shared_memory, NULL);
    vkDestroyCommandPool(device, commands, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    return 0;
}
