#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000ULL + (uint64_t)(ts.tv_nsec / 1000);
}

static int has_ext(const VkExtensionProperties *exts, uint32_t count, const char *name) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(exts[i].extensionName, name) == 0) return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    const char *icd = (argc > 1) ? argv[1] : "/data/local/tmp/libvulkan_virtio.so";
    void *lib = dlopen(icd, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen(%s) failed: %s\n", icd, dlerror());
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) { fprintf(stderr, "missing gipa\n"); return 2; }

    PFN_vkCreateInstance pCreateInstance = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    VkApplicationInfo app = { .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "vk_venus_render_test", .apiVersion = VK_API_VERSION_1_3 };
    VkInstanceCreateInfo ici = { .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app };
    VkInstance inst = VK_NULL_HANDLE;
    VkResult r = pCreateInstance(&ici, NULL, &inst);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkCreateInstance rc=%d\n", r); return 3; }

    PFN_vkEnumeratePhysicalDevices pEnum = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pProps = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties pMemProps = (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");
    PFN_vkEnumerateDeviceExtensionProperties pEnumExt = (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceQueueFamilyProperties pQFP = (PFN_vkGetPhysicalDeviceQueueFamilyProperties)gipa(inst, "vkGetPhysicalDeviceQueueFamilyProperties");
    PFN_vkCreateDevice pCreateDevice = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr pGDPA = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");

    uint32_t pdCount = 1;
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    r = pEnum(inst, &pdCount, &phys);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) { fprintf(stderr, "enum phys rc=%d count=%u\n", r, pdCount); return 4; }
    if (pdCount == 0) { fprintf(stderr, "no phys dev\n"); return 4; }

    VkPhysicalDeviceProperties props;
    pProps(phys, &props);
    printf("GPU: %s (vendor=0x%04x, device=0x%04x, type=%d, api=%u.%u.%u)\n",
           props.deviceName, props.vendorID, props.deviceID, props.deviceType,
           VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion), VK_VERSION_PATCH(props.apiVersion));

    VkPhysicalDeviceMemoryProperties mp;
    pMemProps(phys, &mp);
    printf("Memory Heaps (%u):\n", mp.memoryHeapCount);
    for (uint32_t i = 0; i < mp.memoryHeapCount; i++) {
        printf("  Heap[%u]: %llu MB flags=0x%x\n", i, (unsigned long long)(mp.memoryHeaps[i].size / (1024 * 1024)), mp.memoryHeaps[i].flags);
    }
    printf("Memory Types (%u):\n", mp.memoryTypeCount);
    int hostMemIdx = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        uint32_t f = mp.memoryTypes[i].propertyFlags;
        printf("  Type[%u]: heap=%u flags=0x%x\n", i, mp.memoryTypes[i].heapIndex, f);
        if (hostMemIdx < 0 && (f & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            hostMemIdx = (int)i;
        }
    }

    uint32_t extCount = 0;
    pEnumExt(phys, NULL, &extCount, NULL);
    VkExtensionProperties *exts = (VkExtensionProperties *)calloc(extCount, sizeof(VkExtensionProperties));
    pEnumExt(phys, NULL, &extCount, exts);
    const char *checkExts[] = {
        "VK_KHR_external_memory_fd",
        "VK_EXT_external_memory_host",
        "VK_EXT_external_memory_dma_buf",
        "VK_KHR_dedicated_allocation",
        "VK_KHR_bind_memory2",
        "VK_KHR_sampler_ycbcr_conversion",
        "VK_KHR_external_semaphore_fd",
        "VK_EXT_image_drm_format_modifier",
    };
    printf("Device Extensions (%u total):\n", extCount);
    for (size_t i = 0; i < sizeof(checkExts) / sizeof(checkExts[0]); i++) {
        printf("  %s: %s\n", checkExts[i], has_ext(exts, extCount, checkExts[i]) ? "YES" : "NO");
    }

    uint32_t qfCount = 0;
    pQFP(phys, &qfCount, NULL);
    VkQueueFamilyProperties *qfps = (VkQueueFamilyProperties *)calloc(qfCount, sizeof(VkQueueFamilyProperties));
    pQFP(phys, &qfCount, qfps);
    uint32_t qfIdx = 0;
    for (uint32_t i = 0; i < qfCount; i++) {
        if (qfps[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) { qfIdx = i; break; }
    }

    const char *reqExts[4];
    uint32_t reqExtCount = 0;
    if (has_ext(exts, extCount, "VK_KHR_external_memory"))
        reqExts[reqExtCount++] = "VK_KHR_external_memory";
    if (has_ext(exts, extCount, "VK_KHR_external_memory_fd"))
        reqExts[reqExtCount++] = "VK_KHR_external_memory_fd";
    if (has_ext(exts, extCount, "VK_EXT_external_memory_dma_buf"))
        reqExts[reqExtCount++] = "VK_EXT_external_memory_dma_buf";
    printf("Enabling %u device exts\n", reqExtCount);

    float prio = 1.0f;
    VkDeviceQueueCreateInfo dqci = { .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueFamilyIndex = qfIdx, .queueCount = 1, .pQueuePriorities = &prio };
    VkDeviceCreateInfo dci = {
        .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
        .queueCreateInfoCount = 1,
        .pQueueCreateInfos = &dqci,
        .enabledExtensionCount = reqExtCount,
        .ppEnabledExtensionNames = reqExtCount ? reqExts : NULL,
    };
    VkDevice dev = VK_NULL_HANDLE;
    r = pCreateDevice(phys, &dci, NULL, &dev);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkCreateDevice rc=%d\n", r); return 5; }
    printf("vkCreateDevice OK (qf=%u)\n", qfIdx);

#define LOAD_DEV(fn) PFN_##fn p_##fn = (PFN_##fn)pGDPA(dev, #fn)
    LOAD_DEV(vkGetDeviceQueue);
    LOAD_DEV(vkCreateImage);
    LOAD_DEV(vkGetImageMemoryRequirements);
    LOAD_DEV(vkGetImageSubresourceLayout);
    LOAD_DEV(vkAllocateMemory);
    LOAD_DEV(vkBindImageMemory);
    LOAD_DEV(vkMapMemory);
    LOAD_DEV(vkUnmapMemory);
    LOAD_DEV(vkCreateCommandPool);
    LOAD_DEV(vkAllocateCommandBuffers);
    LOAD_DEV(vkBeginCommandBuffer);
    LOAD_DEV(vkEndCommandBuffer);
    LOAD_DEV(vkCmdPipelineBarrier);
    LOAD_DEV(vkCmdClearColorImage);
    LOAD_DEV(vkQueueSubmit);
    LOAD_DEV(vkQueueWaitIdle);
    LOAD_DEV(vkDestroyImage);
    LOAD_DEV(vkFreeMemory);
    LOAD_DEV(vkDestroyCommandPool);
    LOAD_DEV(vkDestroyDevice);

    VkQueue q = VK_NULL_HANDLE;
    p_vkGetDeviceQueue(dev, qfIdx, 0, &q);

    VkImageCreateInfo imgInfo = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = { 256, 256, 1 },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_LINEAR,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    VkImage img = VK_NULL_HANDLE;
    r = p_vkCreateImage(dev, &imgInfo, NULL, &img);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkCreateImage rc=%d\n", r); return 6; }

    VkMemoryRequirements reqs;
    p_vkGetImageMemoryRequirements(dev, img, &reqs);
    int chosen = -1;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) {
        uint32_t f = mp.memoryTypes[i].propertyFlags;
        if ((reqs.memoryTypeBits & (1u << i)) &&
            (f & (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) ==
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) {
            chosen = (int)i;
            break;
        }
    }
    if (chosen < 0) { fprintf(stderr, "no host visible coherent mem type matching bits 0x%x\n", reqs.memoryTypeBits); return 7; }
    printf("Image reqs: size=%llu align=%llu bits=0x%x chosen=%d\n",
           (unsigned long long)reqs.size, (unsigned long long)reqs.alignment, reqs.memoryTypeBits, chosen);

    VkMemoryAllocateInfo mai = {
        .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .allocationSize = reqs.size,
        .memoryTypeIndex = (uint32_t)chosen,
    };
    VkDeviceMemory mem = VK_NULL_HANDLE;
    r = p_vkAllocateMemory(dev, &mai, NULL, &mem);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkAllocateMemory rc=%d\n", r); return 8; }
    r = p_vkBindImageMemory(dev, img, mem, 0);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkBindImageMemory rc=%d\n", r); return 9; }

    VkImageSubresource sub = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .mipLevel = 0, .arrayLayer = 0 };
    VkSubresourceLayout layout;
    p_vkGetImageSubresourceLayout(dev, img, &sub, &layout);
    printf("Subresource layout: offset=%llu rowPitch=%llu size=%llu\n",
           (unsigned long long)layout.offset, (unsigned long long)layout.rowPitch, (unsigned long long)layout.size);

    uint8_t *ptr = NULL;
    r = p_vkMapMemory(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&ptr);
    if (r != VK_SUCCESS || !ptr) { fprintf(stderr, "vkMapMemory rc=%d\n", r); return 10; }
    memset(ptr, 0x33, (size_t)reqs.size);

    VkCommandPoolCreateInfo cpci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .queueFamilyIndex = qfIdx };
    VkCommandPool pool = VK_NULL_HANDLE;
    r = p_vkCreateCommandPool(dev, &cpci, NULL, &pool);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkCreateCommandPool rc=%d\n", r); return 11; }

    VkCommandBufferAllocateInfo cbai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    VkCommandBuffer cb = VK_NULL_HANDLE;
    r = p_vkAllocateCommandBuffers(dev, &cbai, &cb);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkAllocateCommandBuffers rc=%d\n", r); return 12; }

    VkCommandBufferBeginInfo cbbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    p_vkBeginCommandBuffer(cb, &cbbi);

    VkImageMemoryBarrier b1 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = 0,
        .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b1);

    VkClearColorValue color = { .float32 = { 1.0f, 0.25f, 0.5f, 1.0f } };
    VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
    p_vkCmdClearColorImage(cb, img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &color, 1, &range);

    VkImageMemoryBarrier b2 = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
        .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = img,
        .subresourceRange = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 },
    };
    p_vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 0, NULL, 0, NULL, 1, &b2);

    r = p_vkEndCommandBuffer(cb);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkEndCommandBuffer rc=%d\n", r); return 13; }

    uint64_t t0 = now_us();
    VkSubmitInfo si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cb };
    r = p_vkQueueSubmit(q, 1, &si, VK_NULL_HANDLE);
    if (r != VK_SUCCESS) { fprintf(stderr, "vkQueueSubmit rc=%d\n", r); return 14; }
    r = p_vkQueueWaitIdle(q);
    uint64_t dt = now_us() - t0;
    if (r != VK_SUCCESS) { fprintf(stderr, "vkQueueWaitIdle rc=%d\n", r); return 15; }

    uint8_t *p0 = ptr + layout.offset;
    uint8_t *pMid = ptr + layout.offset + 128 * layout.rowPitch + 128 * 4;
    printf("Clear submit+wait: %llu us\n", (unsigned long long)dt);
    printf("Pixel(0,0):     RGBA = %02X %02X %02X %02X (expected FF 40 80 FF)\n", p0[0], p0[1], p0[2], p0[3]);
    printf("Pixel(128,128): RGBA = %02X %02X %02X %02X (expected FF 40 80 FF)\n", pMid[0], pMid[1], pMid[2], pMid[3]);

    int ok = (p0[0] == 0xFF && abs((int)p0[1] - 0x40) <= 1 && abs((int)p0[2] - 0x80) <= 1 && p0[3] == 0xFF &&
              pMid[0] == 0xFF && abs((int)pMid[1] - 0x40) <= 1 && abs((int)pMid[2] - 0x80) <= 1 && pMid[3] == 0xFF);
    printf("RESULT: %s\n", ok ? "PASS" : "FAIL");

    p_vkUnmapMemory(dev, mem);
    p_vkDestroyCommandPool(dev, pool, NULL);
    p_vkDestroyImage(dev, img, NULL);
    p_vkFreeMemory(dev, mem, NULL);
    p_vkDestroyDevice(dev, NULL);
    return ok ? 0 : 20;
}
