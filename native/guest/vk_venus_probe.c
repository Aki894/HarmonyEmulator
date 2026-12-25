#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef int32_t VkResult;
typedef void *VkInstance;
typedef void *VkPhysicalDevice;
typedef void (*PFN_vkVoidFunction)(void);

typedef struct {
    int32_t sType;
    const void *pNext;
    const char *pApplicationName;
    uint32_t applicationVersion;
    const char *pEngineName;
    uint32_t engineVersion;
    uint32_t apiVersion;
} VkApplicationInfo;

typedef struct {
    int32_t sType;
    const void *pNext;
    uint32_t flags;
    const VkApplicationInfo *pApplicationInfo;
    uint32_t enabledLayerCount;
    const char *const *ppEnabledLayerNames;
    uint32_t enabledExtensionCount;
    const char *const *ppEnabledExtensionNames;
} VkInstanceCreateInfo;

typedef struct {
    uint32_t apiVersion;
    uint32_t driverVersion;
    uint32_t vendorID;
    uint32_t deviceID;
    int32_t deviceType;
    char deviceName[256];
    uint8_t pipelineCacheUUID[16];
    uint8_t pad[1024];
} VkPhysicalDeviceProperties;

typedef PFN_vkVoidFunction (*PFN_vkGetInstanceProcAddr)(VkInstance, const char *);
typedef VkResult (*PFN_vkCreateInstance)(const VkInstanceCreateInfo *, const void *, VkInstance *);
typedef VkResult (*PFN_vkEnumeratePhysicalDevices)(VkInstance, uint32_t *, VkPhysicalDevice *);
typedef void (*PFN_vkGetPhysicalDeviceProperties)(VkPhysicalDevice, VkPhysicalDeviceProperties *);

int main(int argc, char **argv) {
    const char *icd = (argc > 1) ? argv[1] : "/data/local/tmp/libvulkan_virtio.so";
    void *lib = dlopen(icd, RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        fprintf(stderr, "dlopen(%s) failed: %s\n", icd, dlerror());
        return 1;
    }
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vk_icdGetInstanceProcAddr");
    if (!gipa) gipa = (PFN_vkGetInstanceProcAddr)dlsym(lib, "vkGetInstanceProcAddr");
    if (!gipa) {
        fprintf(stderr, "missing vkGetInstanceProcAddr\n");
        return 2;
    }

    PFN_vkCreateInstance pCreate = (PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance");
    if (!pCreate) {
        fprintf(stderr, "missing vkCreateInstance\n");
        return 3;
    }

    VkApplicationInfo app = {0};
    app.sType = 0; /* VK_STRUCTURE_TYPE_APPLICATION_INFO */
    app.pApplicationName = "vk_venus_probe";
    app.apiVersion = (1u << 22) | (3u << 12); /* Vulkan 1.3 */

    VkInstanceCreateInfo ici = {0};
    ici.sType = 1; /* VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO */
    ici.pApplicationInfo = &app;

    VkInstance inst = NULL;
    VkResult r = pCreate(&ici, NULL, &inst);
    if (r != 0 || !inst) {
        fprintf(stderr, "vkCreateInstance failed: %d\n", r);
        return 4;
    }

    PFN_vkEnumeratePhysicalDevices pEnum = (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties pProps = (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    if (!pEnum || !pProps) {
        fprintf(stderr, "missing enum/props funcs\n");
        return 5;
    }

    uint32_t count = 0;
    r = pEnum(inst, &count, NULL);
    printf("vkEnumeratePhysicalDevices count=%u (rc=%d)\n", count, r);
    if (count == 0) return 6;
    if (count > 8) count = 8;
    VkPhysicalDevice devs[8];
    r = pEnum(inst, &count, devs);
    for (uint32_t i = 0; i < count; i++) {
        VkPhysicalDeviceProperties props;
        memset(&props, 0, sizeof(props));
        pProps(devs[i], &props);
        printf("GPU[%u]: %s (vendor=0x%04x, device=0x%04x, type=%d, api=%u.%u.%u)\n",
               i, props.deviceName, props.vendorID, props.deviceID, props.deviceType,
               props.apiVersion >> 22, (props.apiVersion >> 12) & 0x3ff, props.apiVersion & 0xfff);
    }
    return 0;
}
