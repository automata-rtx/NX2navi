/* Clear an app-owned Win32 swapchain image, check its bytes, and queue one present. */
#define WIN32_LEAN_AND_MEAN
#define VK_USE_PLATFORM_WIN32_KHR
#include <windows.h>
#include <psapi.h>
#include <vulkan/vulkan.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static void fail(const char *what, int code) {
    fprintf(stderr, "%s failed (%d)\n", what, code);
    exit(1);
}

#define VK(call) do { VkResult result = (call); if (result != VK_SUCCESS) fail(#call, result); } while (0)

static HWND make_window(HINSTANCE instance) {
    wchar_t expected[128], owned[128], active[128];
    DWORD size = 0;
    HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!GetEnvironmentVariableW(L"NX2NAVI_TEST_DESKTOP_NAME", expected, 128) || !input ||
        !GetUserObjectInformationW(GetThreadDesktop(GetCurrentThreadId()), UOI_NAME, owned, sizeof owned, &size) ||
        !GetUserObjectInformationW(input, UOI_NAME, active, sizeof active, &size) || wcscmp(owned, expected) ||
        !wcscmp(active, owned)) fail("Isolated desktop check before window creation", GetLastError());
    CloseDesktop(input);
    HWND window = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, L"STATIC", L"Private Vulkan probe",
                                WS_POPUP, 0, 0, 64, 64, NULL, NULL, instance, NULL);
    if (!window || !SetWindowPos(window, HWND_BOTTOM, 0, 0, 64, 64, SWP_NOACTIVATE | SWP_SHOWWINDOW))
        fail("Private Vulkan window", GetLastError());
    return window;
}

static void transition(VkCommandBuffer command, VkImage image, VkImageLayout old_layout, VkImageLayout new_layout,
                       VkPipelineStageFlags source, VkPipelineStageFlags target, VkAccessFlags from, VkAccessFlags to) {
    const VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .oldLayout = old_layout,
        .newLayout = new_layout, .srcAccessMask = from, .dstAccessMask = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
    vkCmdPipelineBarrier(command, source, target, 0, 0, NULL, 0, NULL, 1, &barrier);
}

int main(void) {
    HINSTANCE native = GetModuleHandleW(NULL);
    HWND window = make_window(native);
    const char *instance_exts[] = {VK_KHR_SURFACE_EXTENSION_NAME, VK_KHR_WIN32_SURFACE_EXTENSION_NAME};
    const VkInstanceCreateInfo instance_info = {.sType=VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
        .enabledExtensionCount=2, .ppEnabledExtensionNames=instance_exts};
    VkInstance instance;
    VK(vkCreateInstance(&instance_info, NULL, &instance));
    const VkWin32SurfaceCreateInfoKHR surface_info = {.sType=VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR,
        .hinstance=native, .hwnd=window};
    VkSurfaceKHR surface;
    VK(vkCreateWin32SurfaceKHR(instance, &surface_info, NULL, &surface));

    uint32_t count = 0, family = 0;
    VkPhysicalDevice physical = VK_NULL_HANDLE;
    VK(vkEnumeratePhysicalDevices(instance, &count, NULL));
    if (!count || count > 16) fail("Physical device count", count);
    VkPhysicalDevice devices[16];
    VK(vkEnumeratePhysicalDevices(instance, &count, devices));
    for (uint32_t i = 0; i < count && !physical; ++i) {
        uint32_t families = 0;
        VkQueueFamilyProperties properties[64];
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, NULL);
        if (families > 64) fail("Queue family count", families);
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &families, properties);
        for (uint32_t j = 0; j < families; ++j) {
            VkBool32 present = VK_FALSE;
            VK(vkGetPhysicalDeviceSurfaceSupportKHR(devices[i], j, surface, &present));
            if (present && properties[j].queueCount && (properties[j].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                physical = devices[i];
                family = j;
                break;
            }
        }
    }
    if (!physical) fail("Private desktop Vulkan graphics/present queue", 0);

    const float priority = 1.0f;
    const VkDeviceQueueCreateInfo queue_info = {.sType=VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex=family, .queueCount=1, .pQueuePriorities=&priority};
    const char *device_ext = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    const VkDeviceCreateInfo device_info = {.sType=VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount=1,.pQueueCreateInfos=&queue_info,.enabledExtensionCount=1,.ppEnabledExtensionNames=&device_ext};
    VkDevice device;
    VK(vkCreateDevice(physical, &device_info, NULL, &device));
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);

    VkSurfaceCapabilitiesKHR caps;
    VK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(physical, surface, &caps));
    VkExtent2D size = caps.currentExtent;
    if (size.width == UINT32_MAX) size = (VkExtent2D){64,64};
    if (!size.width || !size.height || size.width > 128 || size.height > 128) fail("Swapchain size", size.width);
    const VkImageUsageFlags usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((caps.supportedUsageFlags & usage) != usage) fail("Swapchain transfer support", caps.supportedUsageFlags);
    VkSurfaceFormatKHR formats[64], selected = {VK_FORMAT_UNDEFINED, 0};
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, NULL));
    if (!count || count > 64) fail("Surface format count", count);
    VK(vkGetPhysicalDeviceSurfaceFormatsKHR(physical, surface, &count, formats));
    for (uint32_t i = 0; i < count; ++i) {
        if (formats[i].format == VK_FORMAT_B8G8R8A8_UNORM || formats[i].format == VK_FORMAT_R8G8B8A8_UNORM) {
            selected = formats[i];
            break;
        }
    }
    if (selected.format == VK_FORMAT_UNDEFINED) fail("Linear 8-bit swapchain format", 0);
    VkPresentModeKHR modes[16], mode = VK_PRESENT_MODE_FIFO_KHR;
    VK(vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, NULL));
    if (!count || count > 16) fail("Surface present mode count", count);
    VK(vkGetPhysicalDeviceSurfacePresentModesKHR(physical, surface, &count, modes));
    for (uint32_t i = 0; i < count; ++i) if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = modes[i];
    const VkSwapchainCreateInfoKHR swap_info = {.sType=VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface=surface,
        .minImageCount=caps.minImageCount, .imageFormat=selected.format, .imageColorSpace=selected.colorSpace,
        .imageExtent=size, .imageArrayLayers=1, .imageUsage=usage, .imageSharingMode=VK_SHARING_MODE_EXCLUSIVE,
        .preTransform=caps.currentTransform, .compositeAlpha=caps.supportedCompositeAlpha & (~caps.supportedCompositeAlpha+1),
        .presentMode=mode, .clipped=VK_TRUE};
    VkSwapchainKHR swap;
    VK(vkCreateSwapchainKHR(device, &swap_info, NULL, &swap));
    VkImage images[16];
    VK(vkGetSwapchainImagesKHR(device, swap, &count, NULL));
    if (!count || count > 16) fail("Swapchain image count", count);
    VK(vkGetSwapchainImagesKHR(device, swap, &count, images));

    const size_t pixels = (size_t)size.width * size.height;
    const VkBufferCreateInfo buffer_info = {.sType=VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,.size=pixels*4,
        .usage=VK_BUFFER_USAGE_TRANSFER_DST_BIT,.sharingMode=VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buffer;
    VK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
    VkMemoryRequirements requirements;
    VkPhysicalDeviceMemoryProperties memory;
    vkGetBufferMemoryRequirements(device, buffer, &requirements);
    vkGetPhysicalDeviceMemoryProperties(physical, &memory);
    uint32_t type = 0;
    for (; type < memory.memoryTypeCount; ++type) {
        if ((requirements.memoryTypeBits & (1u << type)) &&
            (memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) break;
    }
    if (type == memory.memoryTypeCount) fail("Host-visible readback memory", 0);
    const VkMemoryAllocateInfo allocation = {.sType=VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize=requirements.size, .memoryTypeIndex=type};
    VkDeviceMemory bytes;
    VK(vkAllocateMemory(device, &allocation, NULL, &bytes));
    VK(vkBindBufferMemory(device, buffer, bytes, 0));

    const VkSemaphoreCreateInfo semaphore_info = {.sType=VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkSemaphore available, ready;
    VK(vkCreateSemaphore(device, &semaphore_info, NULL, &available));
    VK(vkCreateSemaphore(device, &semaphore_info, NULL, &ready));
    uint32_t index;
    VkResult acquired = vkAcquireNextImageKHR(device, swap, 4000000000ULL, available, VK_NULL_HANDLE, &index);
    if (acquired != VK_SUCCESS && acquired != VK_SUBOPTIMAL_KHR) fail("Acquire private swapchain image", acquired);
    VkImage image = images[index];
    const VkCommandPoolCreateInfo pool_info = {.sType=VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,.queueFamilyIndex=family};
    VkCommandPool pool;
    VK(vkCreateCommandPool(device, &pool_info, NULL, &pool));
    const VkCommandBufferAllocateInfo command_info = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,.commandPool=pool,
        .level=VK_COMMAND_BUFFER_LEVEL_PRIMARY,.commandBufferCount=1};
    VkCommandBuffer command;
    VK(vkAllocateCommandBuffers(device, &command_info, &command));
    const VkCommandBufferBeginInfo begin = {.sType=VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .flags=VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    VK(vkBeginCommandBuffer(command, &begin));
    transition(command, image, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    const VkClearColorValue red = {.float32={1,0,0,1}};
    const VkImageSubresourceRange color = {VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1};
    vkCmdClearColorImage(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &red, 1, &color);
    transition(command, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
    const VkBufferImageCopy copy = {.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1},.imageExtent={size.width,size.height,1}};
    vkCmdCopyImageToBuffer(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buffer, 1, &copy);
    const VkMemoryBarrier host = {.sType=VK_STRUCTURE_TYPE_MEMORY_BARRIER,.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT,
                                  .dstAccessMask=VK_ACCESS_HOST_READ_BIT};
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, NULL, 0, NULL);
    transition(command, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
               VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, VK_ACCESS_TRANSFER_READ_BIT, 0);
    VK(vkEndCommandBuffer(command));
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
    const VkSubmitInfo submit = {.sType=VK_STRUCTURE_TYPE_SUBMIT_INFO,.waitSemaphoreCount=1,.pWaitSemaphores=&available,
        .pWaitDstStageMask=&wait_stage,.commandBufferCount=1,.pCommandBuffers=&command,.signalSemaphoreCount=1,.pSignalSemaphores=&ready};
    VK(vkQueueSubmit(queue, 1, &submit, VK_NULL_HANDLE));
    const VkPresentInfoKHR present = {.sType=VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,.waitSemaphoreCount=1,.pWaitSemaphores=&ready,
        .swapchainCount=1,.pSwapchains=&swap,.pImageIndices=&index};
    VkResult shown = vkQueuePresentKHR(queue, &present);
    if (shown != VK_SUCCESS && shown != VK_SUBOPTIMAL_KHR) fail("Present private swapchain image", shown);
    VK(vkQueueWaitIdle(queue));

    void *mapped;
    VK(vkMapMemory(device, bytes, 0, VK_WHOLE_SIZE, 0, &mapped));
    if (!(memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
        const VkMappedMemoryRange read = {.sType=VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,.memory=bytes,.size=VK_WHOLE_SIZE};
        VK(vkInvalidateMappedMemoryRanges(device, 1, &read));
    }
    const unsigned char rgba[4] = {255,0,0,255}, bgra[4] = {0,0,255,255};
    const unsigned char *expected = selected.format == VK_FORMAT_B8G8R8A8_UNORM ? bgra : rgba;
    for (size_t i = 0; i < pixels; ++i)
        if (memcmp((unsigned char *)mapped + i*4, expected, 4)) fail("Exact app-owned readback pixel", (int)i);
    vkUnmapMemory(device, bytes);

    PROCESS_MEMORY_COUNTERS_EX stats = {.cb=sizeof stats};
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&stats, sizeof stats))
        fail("Probe process commit telemetry", GetLastError());
    printf("private swapchain: %ux%u Vulkan format=%u present=%d exact_pixels=%zu peak_commit_bytes=%zu\n",
           size.width, size.height, selected.format, shown, pixels, (size_t)stats.PeakPagefileUsage);
    vkDestroyCommandPool(device, pool, NULL);
    vkDestroySemaphore(device, ready, NULL);
    vkDestroySemaphore(device, available, NULL);
    vkDestroyBuffer(device, buffer, NULL);
    vkFreeMemory(device, bytes, NULL);
    vkDestroySwapchainKHR(device, swap, NULL);
    vkDestroyDevice(device, NULL);
    vkDestroySurfaceKHR(instance, surface, NULL);
    vkDestroyInstance(instance, NULL);
    Sleep(150);
    DestroyWindow(window);
    return 0;
}
