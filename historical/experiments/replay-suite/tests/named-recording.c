#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

#define VK_REC_IMPL
#include "cfg.h"
#include "host.h"
#include "platform/platform.h"
#include "vk.h"
#include "vk_named_record.h"
#include "vk_record_cost.h"

void rt_fatal(const char *message, ...) {
    va_list args;
    va_start(args, message);
    vfprintf(stderr, message, args);
    va_end(args);
    abort();
}

uint64_t plat_now_ns(void) {
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    return now.QuadPart;
}

// Keep the ordinary single-recorder path dormant so every asynchronous command below passes through the real job queue.
VkCaps vk_caps;
unsigned rt_trace;
const char *cfg_get(const char *name) { (void)name; return NULL; }
int rt_knob(const char *name, const char *fallback) { (void)name; return atoi(fallback); }
int rt_ab(void) { return 0; }
void rt_log(const char *line, ...) { (void)line; }
void plat_event_set(PlatEvent *e) { (void)e; abort(); }
void plat_event_init(PlatEvent *e, int manual, int initial) { (void)e; (void)manual; (void)initial; abort(); }
int plat_event_wait_ns(PlatEvent *e, uint64_t ns) { (void)e; (void)ns; abort(); }
void plat_thread_priority(int priority) { (void)priority; abort(); }
int plat_thread_priority_get(void) { abort(); }
void plat_sleep_ns(uint64_t ns) { (void)ns; abort(); }
void plat_yield(void) { abort(); }
PlatThread *plat_thread_new(PlatThreadFn fn, void *arg, const char *name) {
    (void)fn; (void)arg; (void)name;
    abort();
}

void vk_pass_mark_cmd(VkCommandBuffer cb, uint32_t id, int end) { (void)cb; (void)id; (void)end; }
void vk_crumb(VkCommandBuffer cb, int kind, uint64_t n) { (void)cb; (void)kind; (void)n; }

static DWORD WINAPI consume(void *arg) {
    assert(vk_named_record_take(arg));
    return 0;
}

#ifndef NAMED_VULKAN_DRIVER_SMOKE
enum { DRAWS = 1900 };
static DWORD owner;
static HANDLE first_started, release_first;
static struct {
    uint32_t copies, draws, ends;
    uintptr_t sampler;
    uint32_t base_offset;
} seen[2];

static unsigned slot(VkCommandBuffer cb) {
    uintptr_t i = (uintptr_t)cb;
    assert(i >= 1 && i <= 2);
    return (unsigned)i - 1;
}

VKAPI_ATTR void VKAPI_CALL vkCmdBindDescriptorSets(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipelineLayout layout,
    uint32_t first, uint32_t n, const VkDescriptorSet *sets, uint32_t nd, const uint32_t *offsets) {
    (void)bp; (void)layout;
    unsigned i = slot(cb);
    assert(GetCurrentThreadId() != owner && first == 3 && n == 1 && nd == 2);
    assert((uintptr_t)sets[0] == seen[i].sampler && offsets[0] == seen[i].base_offset && offsets[1] == 512);
    ++seen[i].copies;
}

VKAPI_ATTR void VKAPI_CALL vkCmdDraw(VkCommandBuffer cb, uint32_t n, uint32_t instances,
    uint32_t first, uint32_t first_instance) {
    (void)n; (void)instances; (void)first_instance;
    unsigned i = slot(cb);
    if (first == 0 && i == 0) assert(GetCurrentThreadId() == owner);
    else assert(GetCurrentThreadId() != owner && seen[i].copies == 1);
    assert(first == seen[i].draws++);
}

VKAPI_ATTR VkResult VKAPI_CALL vkEndCommandBuffer(VkCommandBuffer cb) {
    unsigned i = slot(cb);
    assert(GetCurrentThreadId() != owner && seen[i].draws == DRAWS);
    if (!i) {
        SetEvent(first_started);
        assert(WaitForSingleObject(release_first, 10000) == WAIT_OBJECT_0);
    }
    ++seen[i].ends;
    return VK_SUCCESS;
}

static void publish(VkNamedRecordQueue *queue, VkNamedRecordJob *recording, unsigned i) {
    VkCommandBuffer cb = (VkCommandBuffer)(uintptr_t)(i + 1);
    vk_named_record_begin(&recording->tape, cb);
    if (!i) {
        rc_vkCmdDraw(cb, 3, 1, 0, 0);
        rec_drain();
        assert(seen[i].draws == 1);
    }
    VkDescriptorSet set = (VkDescriptorSet)(uintptr_t)(321 + i);
    uint32_t offsets[] = {128 + i, 512};
    seen[i].sampler = (uintptr_t)set;
    seen[i].base_offset = offsets[0];
    rc_vkCmdBindDescriptorSets(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, VK_NULL_HANDLE, 3, 1, &set, 2, offsets);
    set = VK_NULL_HANDLE;
    offsets[0] = offsets[1] = 0;
    for (uint32_t k = i ? 0u : 1u; k < DRAWS; ++k) {
        rc_vkCmdDraw(cb, 3, 1, k, 0);
        vk_named_record_note_indirect(cb);
    }
    vk_named_record_detach(recording->tape);
    vk_named_record_publish(queue, recording);
}

int main(void) {
    owner = GetCurrentThreadId();
    first_started = CreateEventW(NULL, TRUE, FALSE, NULL);
    release_first = CreateEventW(NULL, TRUE, FALSE, NULL);
    assert(first_started && release_first);
    VkNamedRecordJob recording[2] = {0};
    VkNamedRecordQueue queue = {0};
    publish(&queue, &recording[0], 0);
    HANDLE first = CreateThread(NULL, 0, consume, &queue, 0, NULL);
    assert(first && WaitForSingleObject(first_started, 10000) == WAIT_OBJECT_0);
    publish(&queue, &recording[1], 1);
    HANDLE second = CreateThread(NULL, 0, consume, &queue, 0, NULL);
    assert(second && WaitForSingleObject(second, 10000) == WAIT_OBJECT_0);
    assert(seen[1].ends == 1 && !seen[0].ends);
    SetEvent(release_first);
    assert(WaitForSingleObject(first, 10000) == WAIT_OBJECT_0);
    assert(seen[0].ends == 1 && recording[0].worker_draws == DRAWS - 1 && recording[1].worker_draws == DRAWS);
    assert(recording[0].indirect_draws == recording[0].worker_draws && recording[1].indirect_draws == recording[1].worker_draws);
    assert(recording[0].done && recording[1].done && !vk_named_record_pending(&queue));
    CloseHandle(first);
    CloseHandle(second);
    CloseHandle(first_started);
    CloseHandle(release_first);

    VkRecordCost profile = {0}, measured = {0};
    uint32_t cuts[2];
    vk_record_cost_targets(&profile, 160, 2, 32, cuts);
    assert(cuts[0] == 80);
    vk_record_cost_add(&measured, 160, 0, 80, 300000);
    vk_record_cost_add(&measured, 160, 80, 160, 100000);
    vk_record_cost_update(&profile, &measured);
    vk_record_cost_targets(&profile, 160, 2, 32, cuts);
    assert(cuts[0] == 53);
    vk_record_cost_targets(&profile, 97, 3, 32, cuts);
    assert(cuts[0] >= 32 && cuts[1] - cuts[0] >= 32 && 97 - cuts[1] >= 32);
    puts("Named recorder: copied indirect binds, ordered packets on two worker threads, owner drain, measured cuts");
    return 0;
}
#else

static void memory_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 dest, VkAccessFlags2 access) {
    VkMemoryBarrier2 barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = dest, .dstAccessMask = access};
    VkDependencyInfo info = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
        .pMemoryBarriers = &barrier};
    rc_vkCmdPipelineBarrier2(cb, &info);
}

int main(void) {
    VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
    VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &application};
    VkInstance instance;
    assert(vkCreateInstance(&instance_info, NULL, &instance) == VK_SUCCESS);
    VkPhysicalDevice gpus[8];
    uint32_t physical_count = sizeof gpus / sizeof gpus[0];
    VkResult status = vkEnumeratePhysicalDevices(instance, &physical_count, gpus);
    assert((status == VK_SUCCESS || status == VK_INCOMPLETE) && physical_count);
    uint32_t family = UINT32_MAX;
    VkPhysicalDevice gpu = VK_NULL_HANDLE;
    for (uint32_t g = 0; g < physical_count && !gpu; ++g) {
        VkPhysicalDeviceProperties properties;
        vkGetPhysicalDeviceProperties(gpus[g], &properties);
        if (properties.apiVersion < VK_API_VERSION_1_3) continue;
        VkPhysicalDeviceSynchronization2Features sync = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES};
        VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &sync};
        vkGetPhysicalDeviceFeatures2(gpus[g], &features);
        if (!sync.synchronization2) continue;
        VkQueueFamilyProperties families[32];
        uint32_t n = sizeof families / sizeof families[0];
        vkGetPhysicalDeviceQueueFamilyProperties(gpus[g], &n, families);
        for (uint32_t i = 0; i < n; ++i) if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) {
            gpu = gpus[g];
            family = i;
            break;
        }
    }
    assert(gpu && family != UINT32_MAX);
    const float priority = 1;
    VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = family,
        .queueCount = 1, .pQueuePriorities = &priority};
    VkPhysicalDeviceSynchronization2Features sync = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES,
        .synchronization2 = VK_TRUE};
    VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &sync,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
    VkDevice device;
    assert(vkCreateDevice(gpu, &device_info, NULL, &device) == VK_SUCCESS);
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    VkCommandPool pools[2];
    VkCommandBuffer cbs[2];
    for (unsigned i = 0; i < 2; ++i) {
        VkCommandPoolCreateInfo info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = family};
        assert(vkCreateCommandPool(device, &info, NULL, &pools[i]) == VK_SUCCESS);
        VkCommandBufferAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pools[i], .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        assert(vkAllocateCommandBuffers(device, &allocation, &cbs[i]) == VK_SUCCESS);
    }
    VkBuffer buffer;
    VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 64,
        .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    assert(vkCreateBuffer(device, &buffer_info, NULL, &buffer) == VK_SUCCESS);
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(device, buffer, &req);
    VkPhysicalDeviceMemoryProperties properties;
    vkGetPhysicalDeviceMemoryProperties(gpu, &properties);
    uint32_t type = UINT32_MAX;
    const VkMemoryPropertyFlags host = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < properties.memoryTypeCount; ++i)
        if ((req.memoryTypeBits & (1u << i)) && (properties.memoryTypes[i].propertyFlags & host) == host) {
            type = i;
            break;
        }
    assert(type != UINT32_MAX);
    VkMemoryAllocateInfo allocation = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = type};
    VkDeviceMemory memory;
    assert(vkAllocateMemory(device, &allocation, NULL, &memory) == VK_SUCCESS);
    assert(vkBindBufferMemory(device, buffer, memory, 0) == VK_SUCCESS);

    VkNamedRecordQueue work = {0};
    VkNamedRecordJob jobs[2] = {0};
    HANDLE threads[2];
    for (unsigned i = 0; i < 2; ++i) {
        VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        assert(vkBeginCommandBuffer(cbs[i], &begin) == VK_SUCCESS);
        vk_named_record_begin(&jobs[i].tape, cbs[i]);
        if (i) memory_barrier(cbs[i], VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        rc_vkCmdFillBuffer(cbs[i], buffer, i ? 16 : 0, i ? 32 : 64, i ? 0x51facedu : 0x6ca77eu);
        if (i) memory_barrier(cbs[i], VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
        vk_named_record_detach(jobs[i].tape);
        vk_named_record_publish(&work, &jobs[i]);
        threads[i] = CreateThread(NULL, 0, consume, &work, 0, NULL);
        assert(threads[i]);
    }
    assert(WaitForMultipleObjects(2, threads, TRUE, 10000) == WAIT_OBJECT_0);
    assert(jobs[0].done && jobs[1].done);
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 2, .pCommandBuffers = cbs};
    assert(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE) == VK_SUCCESS);
    assert(vkQueueWaitIdle(queue) == VK_SUCCESS);
    void *mapped;
    assert(vkMapMemory(device, memory, 0, 64, 0, &mapped) == VK_SUCCESS);
    const uint32_t *words = mapped;
    for (unsigned i = 0; i < 16; ++i) assert(words[i] == (i >= 4 && i < 12 ? 0x51facedu : 0x6ca77eu));
    vkUnmapMemory(device, memory);
    for (unsigned i = 0; i < 2; ++i) {
        CloseHandle(threads[i]);
        vkDestroyCommandPool(device, pools[i], NULL);
    }
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, memory, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroyInstance(instance, NULL);
    puts("Named recorder: windowless Vulkan worker command buffers preserved overlapping writes in submission order");
    return 0;
}
#endif
