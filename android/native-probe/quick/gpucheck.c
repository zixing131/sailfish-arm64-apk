#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <vulkan/vulkan.h>

#define DEADLINE(stage) "SFOS_GPU_ERROR=deadline-5s stage=" stage " VkResult=n/a\n"
static const char * _Atomic deadline = DEADLINE("enumerate");

static void timeout(int sig) {
    (void)sig;
    const char *msg = deadline;
    ssize_t written = write(STDERR_FILENO, msg, strlen(msg));
    (void)written;
    _Exit(1);
}

static VkResult allocate(VkDevice device, const VkPhysicalDeviceMemoryProperties *props,
                         VkMemoryRequirements req, VkMemoryPropertyFlags flags, VkDeviceMemory *out) {
    for (uint32_t i = 0; i < props->memoryTypeCount; ++i) {
        if (!(req.memoryTypeBits & (1u << i)) || (props->memoryTypes[i].propertyFlags & flags) != flags)
            continue;
        VkMemoryAllocateInfo info = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = req.size, .memoryTypeIndex = i};
        VkDeviceMemory memory;
        VkResult r = vkAllocateMemory(device, &info, NULL, &memory);
        if (r == VK_SUCCESS) *out = memory;
        return r;
    }
    return VK_ERROR_FEATURE_NOT_PRESENT;
}

#define FAIL(stage) do { \
    fprintf(stderr, "SFOS_GPU_ERROR=%s VkResult=%d pass=%u\n", stage, (int)result, pass); \
    goto done; \
} while (0)
#define CHECK(fn, ...) do { \
    result = fn(__VA_ARGS__); \
    if (result != VK_SUCCESS) FAIL(#fn); \
} while (0)
#define CREATE(out, fn, ...) do { \
    result = fn(__VA_ARGS__, NULL, &(out)); \
    if (result != VK_SUCCESS) { (out) = VK_NULL_HANDLE; FAIL(#fn); } \
} while (0)

int main(void) {
    const char *enabled = getenv("SFOS_DEVICE_TESTS");
    const char *probe = getenv("SFOS_GPU_PROBE");
    if ((!enabled || strcmp(enabled, "1")) && (!probe || strcmp(probe, "1"))) return 1;
    struct sigaction action = {.sa_handler = timeout};
    sigemptyset(&action.sa_mask);
    sigset_t alarms;
    sigemptyset(&alarms);
    sigaddset(&alarms, SIGALRM);
    if (sigaction(SIGALRM, &action, NULL) || sigprocmask(SIG_UNBLOCK, &alarms, NULL)) {
        fputs("SFOS_GPU_ERROR=watchdog VkResult=n/a\n", stderr);
        return 1;
    }
    alarm(5);
    enum { side = 16, bytes = side * side * 4 };
    VkInstance instance = VK_NULL_HANDLE;
    VkPhysicalDevice *devices = NULL, gpu = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkDeviceMemory pixels = VK_NULL_HANDLE, host = VK_NULL_HANDLE;
    VkCommandPool pool = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    void *mapped = NULL;
    uint32_t count = 0, family = 0;
    unsigned pass = 0;
    int ok = 0, pending = 0;
    VkResult result;

    VkInstanceCreateInfo ic = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    CREATE(instance, vkCreateInstance, &ic);
    CHECK(vkEnumeratePhysicalDevices, instance, &count, NULL);
    if (!count) FAIL("no-devices");
    devices = calloc(count, sizeof *devices);
    if (!devices) FAIL("allocate-devices");
    CHECK(vkEnumeratePhysicalDevices, instance, &count, devices);
    for (uint32_t i = 0; i < count; ++i) {
        VkPhysicalDeviceProperties p;
        vkGetPhysicalDeviceProperties(devices[i], &p);
        p.deviceName[strcspn(p.deviceName, "\r\n")] = 0;
        fprintf(stderr, "SFOS_GPU_DEVICE=%u apiVersion=%u.%u.%u deviceName=%s type=%u\n", i,
                VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
                VK_VERSION_PATCH(p.apiVersion), p.deviceName, (unsigned)p.deviceType);
        if (gpu || (p.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU &&
                    p.deviceType != VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)) continue;
        uint32_t n = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, NULL);
        if (!n) continue;
        VkQueueFamilyProperties *queues = calloc(n, sizeof *queues);
        if (!queues) FAIL("allocate-queues");
        vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &n, queues);
        for (family = 0; family < n; ++family) {
            if (queues[family].queueCount && (queues[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
                gpu = devices[i];
                break;
            }
        }
        free(queues);
    }
    if (!gpu) FAIL("no-hardware-graphics-queue");
    deadline = DEADLINE("setup");
    float priority = 1.0f;
    VkDeviceQueueCreateInfo qc = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
        .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
    VkDeviceCreateInfo dc = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1, .pQueueCreateInfos = &qc};
    CREATE(device, vkCreateDevice, gpu, &dc);
    VkQueue queue;
    vkGetDeviceQueue(device, family, 0, &queue);
    VkPhysicalDeviceMemoryProperties props;
    vkGetPhysicalDeviceMemoryProperties(gpu, &props);
    VkMemoryRequirements req;
    VkImageCreateInfo im = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {side, side, 1},
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
    CREATE(image, vkCreateImage, device, &im);
    vkGetImageMemoryRequirements(device, image, &req);
    result = allocate(device, &props, req, 0, &pixels);
    if (result != VK_SUCCESS) FAIL("vkAllocateMemory-image");
    CHECK(vkBindImageMemory, device, image, pixels, 0);
    VkBufferCreateInfo bc = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
        .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    CREATE(buffer, vkCreateBuffer, device, &bc);
    vkGetBufferMemoryRequirements(device, buffer, &req);
    result = allocate(device, &props, req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, &host);
    if (result != VK_SUCCESS) FAIL("vkAllocateMemory-readback");
    CHECK(vkBindBufferMemory, device, buffer, host, 0);
    void *address;
    CHECK(vkMapMemory, device, host, 0, VK_WHOLE_SIZE, 0, &address);
    mapped = address;
    VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
        .memory = host, .size = VK_WHOLE_SIZE};
    VkCommandPoolCreateInfo pc = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
    CREATE(pool, vkCreateCommandPool, device, &pc);
    VkCommandBufferAllocateInfo ca = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
        .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
    VkCommandBuffer cmd;
    CHECK(vkAllocateCommandBuffers, device, &ca, &cmd);
    VkFenceCreateInfo fc = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    CREATE(fence, vkCreateFence, device, &fc);
    VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
        .commandBufferCount = 1, .pCommandBuffers = &cmd};
    VkBufferImageCopy copy = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = im.extent};
    VkBufferMemoryBarrier read = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = buffer, .size = VK_WHOLE_SIZE};
    const uint8_t expected[2][4] = {{255, 0, 0, 255}, {0, 255, 255, 0}};
    for (pass = 1; pass <= 2; ++pass) {
        deadline = pass == 1 ? DEADLINE("clear-readback-1") : DEADLINE("clear-readback-2");
        const uint8_t *rgba = expected[pass - 1];
        VkClearColorValue color;
        for (int c = 0; c < 4; ++c) color.float32[c] = rgba[c] / 255.0f;
        if (pass == 2) CHECK(vkResetFences, device, 1, &fence);
        CHECK(vkBeginCommandBuffer, cmd, &begin);
        VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = pass == 1 ? 0 : VK_ACCESS_TRANSFER_READ_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = pass == 1 ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .image = image,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
        vkCmdClearColorImage(cmd, image, b.newLayout, &color, 1, &b.subresourceRange);
        b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
        b.oldLayout = b.newLayout;
        b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0, 0, NULL, 0, NULL, 1, &b);
        vkCmdCopyImageToBuffer(cmd, image, b.newLayout, buffer, 1, &copy);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0, 0, NULL, 1, &read, 0, NULL);
        CHECK(vkEndCommandBuffer, cmd);
        CHECK(vkQueueSubmit, queue, 1, &submit, fence);
        pending = 1;
        CHECK(vkWaitForFences, device, 1, &fence, VK_TRUE, 5000000000ULL);
        pending = 0;
        CHECK(vkInvalidateMappedMemoryRanges, device, 1, &range);
        for (unsigned i = 0; i < bytes; ++i) {
            uint8_t value = ((const uint8_t *)mapped)[i];
            if (value != rgba[i % 4]) {
                fprintf(stderr, "SFOS_GPU_MISMATCH=pixel:%u channel:%u expected:%u actual:%u\n",
                        i / 4, i % 4, rgba[i % 4], value);
                FAIL("verify");
            }
        }
    }
    ok = 1;
done:
    if (pending) _Exit(1); // A failed wait cannot guarantee resources are idle.
    deadline = DEADLINE("cleanup");
    if (device) {
        vkDestroyFence(device, fence, NULL);
        vkDestroyCommandPool(device, pool, NULL);
        if (mapped) vkUnmapMemory(device, host);
        vkDestroyBuffer(device, buffer, NULL);
        vkFreeMemory(device, host, NULL);
        vkDestroyImage(device, image, NULL);
        vkFreeMemory(device, pixels, NULL);
        vkDestroyDevice(device, NULL);
    }
    free(devices);
    if (instance) vkDestroyInstance(instance, NULL);
    alarm(0);
    if (!ok) return 1;
    puts("SFOS_GPU_CHECK=clear-readback");
    return 0;
}
