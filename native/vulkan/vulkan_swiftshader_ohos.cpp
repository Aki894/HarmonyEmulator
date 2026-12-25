// SPDX-License-Identifier: MIT
// Vulkan ICD wrapper over prebuilt OHOS libvk_swiftshader.so for QEMU arm64_virt HarmonyOS 7.0.0.107.
// Bridges VK_OHOS_external_memory and VK_OHOS_native_buffer onto SwiftShader's VK_KHR_external_memory_fd
// (which mmaps POSIX/dma-buf fds directly) with linear image layout and synchronous fence handoff.

#define VK_USE_PLATFORM_OHOS 1
#define VK_NO_PROTOTYPES 1
#include <vulkan/vulkan.h>
#include <vulkan/vulkan_ohos.h>

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <errno.h>
#include <mutex>
#include <fcntl.h>
#include <poll.h>
#include <string>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

constexpr VkExternalMemoryHandleTypeFlagBits OHOS_HANDLE_BIT_OLD =
    static_cast<VkExternalMemoryHandleTypeFlagBits>(0x00002000);
constexpr VkExternalMemoryHandleTypeFlagBits OHOS_HANDLE_BIT_NEW =
    static_cast<VkExternalMemoryHandleTypeFlagBits>(0x00008000);
constexpr VkExternalMemoryHandleTypeFlags OHOS_HANDLE_BITS =
    OHOS_HANDLE_BIT_OLD | OHOS_HANDLE_BIT_NEW;

struct OhosBufferHandle {
    int32_t fd;
    int32_t width;
    int32_t stride;
    int32_t height;
    int32_t size;
    int32_t format;
    uint64_t usage;
    void *virAddr;
    uint64_t phyAddr;
    uint32_t reserveFds;
    uint32_t reserveInts;
};

using PFN_GetBufferHandle = const OhosBufferHandle *(*)(const struct OH_NativeBuffer *);
using PFN_RefNativeBuffer = int32_t (*)(struct OH_NativeBuffer *);
using PFN_UnrefNativeBuffer = int32_t (*)(struct OH_NativeBuffer *);

struct NativeBufferApi {
    PFN_GetBufferHandle getHandle = nullptr;
    PFN_RefNativeBuffer ref = nullptr;
    PFN_UnrefNativeBuffer unref = nullptr;
    bool resolved = false;
};

std::mutex g_mu;
// Queue operations and synced-image snapshots share this lock; copy helpers may nest.
std::recursive_mutex g_copyMu;
void *g_swLib = nullptr;
bool g_isVenus = false;
void *g_expatLib = nullptr;

static bool IsNonRenderService() {
    static std::atomic<int> state{-1};
    int s = state.load(std::memory_order_relaxed);
    if (s != -1) return s == 1;
    char cmd[256] = {};
    int fd = open("/proc/self/cmdline", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
        ssize_t n = read(fd, cmd, sizeof(cmd) - 1);
        close(fd);
        if (n > 0) cmd[n] = '\0';
    }
    bool nonRs = (strstr(cmd, "render_service") == nullptr);
    state.store(nonRs ? 1 : 0, std::memory_order_relaxed);
    return nonRs;
}

using PFN_OhLogPrint = int (*)(int type, int level, unsigned int domain, const char *tag, const char *fmt, ...);

static void VkAppLog(const char *fmt, ...) {
    if (!IsNonRenderService()) return;
    static PFN_OhLogPrint fnLog = nullptr;
    static std::atomic<bool> resolved{false};
    if (!resolved.load(std::memory_order_acquire)) {
        static std::mutex resMu;
        std::lock_guard<std::mutex> lk(resMu);
        if (!resolved.load(std::memory_order_relaxed)) {
            void *p = dlsym(RTLD_DEFAULT, "OH_LOG_Print");
            if (!p) {
                void *lib = dlopen("libhilog_ndk.z.so", RTLD_NOW);
                if (!lib) lib = dlopen("/system/lib64/ndk/libhilog_ndk.z.so", RTLD_NOW);
                if (lib) p = dlsym(lib, "OH_LOG_Print");
            }
            fnLog = reinterpret_cast<PFN_OhLogPrint>(p);
            resolved.store(true, std::memory_order_release);
        }
    }
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (fnLog) {
        fnLog(0 /*LOG_APP*/, 6 /*LOG_ERROR*/, 0xD001400, "HMOS7VK", "%{public}s", buf);
    } else {
        fprintf(stderr, "HMOS7VK: %s\n", buf);
    }
}
PFN_vkGetInstanceProcAddr g_swGetInstanceProcAddr = nullptr;
PFN_vkGetInstanceProcAddr g_swIcdGetInstanceProcAddr = nullptr;
PFN_vkGetInstanceProcAddr g_swIcdGetPhysicalDeviceProcAddr = nullptr;
PFN_vkCmdBeginRenderPass g_venusCmdBeginRenderPass = nullptr;
PFN_vkCmdPipelineBarrier g_venusCmdPipelineBarrier = nullptr;
PFN_vkCmdPipelineBarrier2 g_venusCmdPipelineBarrier2 = nullptr;

inline VkImageLayout SanitizeVenusLayout(VkImageLayout layout) {
    if (layout == VK_IMAGE_LAYOUT_PRESENT_SRC_KHR ||
        layout == VK_IMAGE_LAYOUT_SHARED_PRESENT_KHR) {
        return VK_IMAGE_LAYOUT_GENERAL;
    }
    return layout;
}
using PFN_Negotiate = VkResult (VKAPI_PTR *)(uint32_t *);
PFN_Negotiate g_swNegotiate = nullptr;
NativeBufferApi g_nbApi;

inline bool IsPrivateOhosStype(VkStructureType s) {
    return static_cast<uint32_t>(s) >= 0x70000000u;
}

inline bool IsAstcFormat(VkFormat fmt) {
    int f = static_cast<int>(fmt);
    return (f >= VK_FORMAT_ASTC_4x4_UNORM_BLOCK && f <= VK_FORMAT_ASTC_12x12_SRGB_BLOCK) ||
           (f >= 1000066000 && f <= 1000066013);
}

inline void IntersectFeatures(VkPhysicalDeviceFeatures &req, const VkPhysicalDeviceFeatures &avail) {
    const size_t n = sizeof(VkPhysicalDeviceFeatures) / sizeof(VkBool32);
    auto *r = reinterpret_cast<VkBool32 *>(&req);
    const auto *a = reinterpret_cast<const VkBool32 *>(&avail);
    for (size_t i = 0; i < n; ++i) {
        r[i] = (r[i] && a[i]) ? VK_TRUE : VK_FALSE;
    }
}

bool HasVenusDrmDevice() {
    struct DrmVirtgpuGetParam {
        uint64_t param;
        uint64_t value;
    };
    // DRM_IOCTL_VIRTGPU_GETPARAM = _IOWR('d', 0x40 + 0x03, struct drm_virtgpu_getparam)
    constexpr unsigned long kGetParamIoctl = _IOWR('d', 0x43, DrmVirtgpuGetParam);
    constexpr uint64_t kParamSupportedCapsetIds = 7;
    constexpr uint64_t kCapsetVenusBit = (1ULL << 4);

    int fd = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    if (fd < 0) return false;
    uint64_t capsets = 0;
    DrmVirtgpuGetParam gp{kParamSupportedCapsetIds, reinterpret_cast<uint64_t>(&capsets)};
    int rc = ioctl(fd, kGetParamIoctl, &gp);
    close(fd);
    return (rc == 0) && ((capsets & kCapsetVenusBit) != 0);
}

bool EnsureSwiftShader() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_swLib) return g_swIcdGetInstanceProcAddr != nullptr;

    const char *overrideBackend = getenv("HMOS7_VK_BACKEND");
    bool tryVenus = !(overrideBackend && strcmp(overrideBackend, "swiftshader") == 0);
    if (tryVenus && HasVenusDrmDevice()) {
        const char *expatPaths[] = {
            "/vendor/lib64/passthrough/libexpat.so.1",
            "/system/lib64/libexpat.so.1",
            "libexpat.so.1",
        };
        for (const char *ep : expatPaths) {
            g_expatLib = dlopen(ep, RTLD_NOW | RTLD_GLOBAL);
            if (g_expatLib) break;
        }
        const char *venusPaths[] = {
            "/vendor/lib64/passthrough/libvulkan_virtio.so",
            "/system/lib64/libvulkan_virtio.so",
            "libvulkan_virtio.so",
        };
        for (const char *vp : venusPaths) {
            void *lib = dlopen(vp, RTLD_NOW | RTLD_LOCAL);
            if (!lib) {
                fprintf(stderr, "hmos7-vk: Venus dlopen(%s) failed: %s\n", vp, dlerror());
                continue;
            }
            auto gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
                dlsym(lib, "vk_icdGetInstanceProcAddr"));
            if (!gipa) gipa = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(lib, "vkGetInstanceProcAddr"));
            if (gipa) {
                g_swLib = lib;
                g_isVenus = true;
                fprintf(stderr, "hmos7-vk: using Apple Metal Venus backend (%s)\n", vp);
                VkAppLog("EnsureSwiftShader: using Venus (%s)", vp);
                break;
            }
            dlclose(lib);
        }
    }

    if (!g_swLib) {
        const char *paths[] = {
            "/vendor/lib64/passthrough/libvk_swiftshader.so",
            "/system/lib64/libvk_swiftshader.so",
            "libvk_swiftshader.so",
        };
        for (const char *p : paths) {
            g_swLib = dlopen(p, RTLD_NOW | RTLD_LOCAL);
            if (g_swLib) break;
        }
        if (g_swLib) {
            g_isVenus = false;
            fprintf(stderr, "hmos7-vk: using SwiftShader fallback backend\n");
            VkAppLog("EnsureSwiftShader: using SwiftShader fallback");
        }
    }

    if (!g_swLib) {
        fprintf(stderr, "hmos7-vk-sw: dlopen backend failed: %s\n", dlerror());
        return false;
    }
    g_swIcdGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(g_swLib, "vk_icdGetInstanceProcAddr"));
    g_swGetInstanceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(g_swLib, "vkGetInstanceProcAddr"));
    if (!g_swIcdGetInstanceProcAddr) g_swIcdGetInstanceProcAddr = g_swGetInstanceProcAddr;
    g_swIcdGetPhysicalDeviceProcAddr = reinterpret_cast<PFN_vkGetInstanceProcAddr>(
        dlsym(g_swLib, "vk_icdGetPhysicalDeviceProcAddr"));
    g_swNegotiate = reinterpret_cast<PFN_Negotiate>(
        dlsym(g_swLib, "vk_icdNegotiateLoaderICDInterfaceVersion"));
    return g_swIcdGetInstanceProcAddr != nullptr;
}

struct SyncedBuffer {
    void *nbPtr = nullptr;
    size_t nbSize = 0;
    int32_t nbStride = 0;
    int32_t nbHeight = 0;
    void *vkPtr = nullptr;
    VkDeviceSize vkOffset = 0;
    VkDeviceSize vkRowPitch = 0;
    VkDeviceSize vkSize = 0;
    bool writable = true;
    VkImage image = VK_NULL_HANDLE;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bpp = 4;
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    bool dirty = false;
};

uint32_t VkFormatBpp(VkFormat fmt) {
    switch (fmt) {
        case VK_FORMAT_R5G6B5_UNORM_PACK16:
            return 2;
        case VK_FORMAT_G8_B8R8_2PLANE_420_UNORM:
        case VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM:
            return 0; // Skip single-plane color copy for multi-planar YUV
        default:
            return 4;
    }
}

void CopyNbToVk(const SyncedBuffer &sb) {
    if (!sb.nbPtr || !sb.vkPtr || sb.nbSize == 0 || sb.vkSize == 0) return;
    uint8_t *dst = static_cast<uint8_t *>(sb.vkPtr) + sb.vkOffset;
    const uint8_t *src = static_cast<const uint8_t *>(sb.nbPtr);
    if (sb.vkRowPitch == 0 || sb.nbStride <= 0 || sb.nbHeight <= 0 ||
        (static_cast<VkDeviceSize>(sb.nbStride) == sb.vkRowPitch && sb.vkOffset == 0)) {
        size_t n = std::min<size_t>(sb.nbSize, static_cast<size_t>(sb.vkSize - std::min(sb.vkOffset, sb.vkSize)));
        memcpy(dst, src, n);
        return;
    }
    size_t rowBytes = std::min<size_t>(static_cast<size_t>(sb.nbStride), static_cast<size_t>(sb.vkRowPitch));
    for (int32_t y = 0; y < sb.nbHeight; ++y) {
        size_t srcOff = static_cast<size_t>(y) * static_cast<size_t>(sb.nbStride);
        size_t dstOff = static_cast<size_t>(y) * static_cast<size_t>(sb.vkRowPitch);
        if (srcOff + rowBytes > sb.nbSize || sb.vkOffset + dstOff + rowBytes > sb.vkSize) break;
        memcpy(dst + dstOff, src + srcOff, rowBytes);
    }
}

void CopyVkToNb(const SyncedBuffer &sb) {
    if (!sb.nbPtr || !sb.vkPtr || sb.nbSize == 0 || sb.vkSize == 0) return;
    const uint8_t *src = static_cast<const uint8_t *>(sb.vkPtr) + sb.vkOffset;
    uint8_t *dst = static_cast<uint8_t *>(sb.nbPtr);
    if (sb.vkRowPitch == 0 || sb.nbStride <= 0 || sb.nbHeight <= 0 ||
        (static_cast<VkDeviceSize>(sb.nbStride) == sb.vkRowPitch && sb.vkOffset == 0)) {
        size_t n = std::min<size_t>(sb.nbSize, static_cast<size_t>(sb.vkSize - std::min(sb.vkOffset, sb.vkSize)));
        memcpy(dst, src, n);
        return;
    }
    size_t rowBytes = std::min<size_t>(static_cast<size_t>(sb.nbStride), static_cast<size_t>(sb.vkRowPitch));
    for (int32_t y = 0; y < sb.nbHeight; ++y) {
        size_t dstOff = static_cast<size_t>(y) * static_cast<size_t>(sb.nbStride);
        size_t srcOff = static_cast<size_t>(y) * static_cast<size_t>(sb.vkRowPitch);
        if (dstOff + rowBytes > sb.nbSize || sb.vkOffset + srcOff + rowBytes > sb.vkSize) break;
        memcpy(dst + dstOff, src + srcOff, rowBytes);
    }
}

bool CreateStagingBuffer(VkDevice device, uint32_t hostMemIdx, VkDeviceSize size,
                         VkBuffer &outBuf, VkDeviceMemory &outMem, void *&outPtr);
void CopyNbToImage(VkDevice device, const SyncedBuffer &sb);
bool CopyImageToNb(VkDevice device, const SyncedBuffer &sb);

const NativeBufferApi &GetNativeBufferApi() {
    std::lock_guard<std::mutex> lk(g_mu);
    if (g_nbApi.resolved) return g_nbApi;
    g_nbApi.resolved = true;
    auto lookup = [](const char *sym) -> void * {
        void *p = dlsym(RTLD_DEFAULT, sym);
        if (p) return p;
        static void *nbLib = nullptr;
        if (!nbLib) {
            nbLib = dlopen("libnative_buffer.so", RTLD_NOW | RTLD_GLOBAL);
            if (!nbLib) nbLib = dlopen("/system/lib64/chipset-sdk-sp/libnative_buffer.so", RTLD_NOW | RTLD_GLOBAL);
            if (!nbLib) nbLib = dlopen("/system/lib64/platformsdk/libnative_buffer.so", RTLD_NOW | RTLD_GLOBAL);
            if (!nbLib) nbLib = dlopen("/system/lib64/libnative_buffer.so", RTLD_NOW | RTLD_GLOBAL);
            if (!nbLib) nbLib = dlopen("libsurface.z.so", RTLD_NOW | RTLD_GLOBAL);
        }
        return nbLib ? dlsym(nbLib, sym) : nullptr;
    };
    g_nbApi.getHandle = reinterpret_cast<PFN_GetBufferHandle>(lookup("OH_NativeBuffer_GetBufferHandle"));
    g_nbApi.ref = reinterpret_cast<PFN_RefNativeBuffer>(lookup("OH_NativeBuffer_Reference"));
    g_nbApi.unref = reinterpret_cast<PFN_UnrefNativeBuffer>(lookup("OH_NativeBuffer_Unreference"));
    return g_nbApi;
}

VkFormat OhosPixelFormatToVk(int32_t fmt) {
    switch (fmt) {
        case 3:  return VK_FORMAT_R5G6B5_UNORM_PACK16;       // PIXEL_FMT_RGB_565
        case 11: return VK_FORMAT_R8G8B8A8_UNORM;            // PIXEL_FMT_RGBX_8888
        case 12: return VK_FORMAT_R8G8B8A8_UNORM;            // PIXEL_FMT_RGBA_8888
        case 19: return VK_FORMAT_B8G8R8A8_UNORM;            // PIXEL_FMT_BGRX_8888
        case 20: return VK_FORMAT_B8G8R8A8_UNORM;            // PIXEL_FMT_BGRA_8888
        case 24: return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;  // PIXEL_FMT_YCBCR_420_SP (NV12)
        case 25: return VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;  // PIXEL_FMT_YCRCB_420_SP (NV21)
        case 28: return VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM; // PIXEL_FMT_YCBCR_420_P
        case 29: return VK_FORMAT_G8_B8_R8_3PLANE_420_UNORM; // PIXEL_FMT_YCRCB_420_P
        default: return VK_FORMAT_UNDEFINED;
    }
}

struct InstanceInfo {
    PFN_vkDestroyInstance destroyInstance = nullptr;
    PFN_vkEnumeratePhysicalDevices enumPhys = nullptr;
    PFN_vkEnumerateDeviceExtensionProperties enumDevExt = nullptr;
    PFN_vkGetPhysicalDeviceFeatures getFeatures = nullptr;
    PFN_vkGetPhysicalDeviceFeatures2 getFeatures2 = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties getFmtProps = nullptr;
    PFN_vkGetPhysicalDeviceFormatProperties2 getFmtProps2 = nullptr;
    PFN_vkGetPhysicalDeviceMemoryProperties getMemProps = nullptr;
    PFN_vkGetPhysicalDeviceProperties2 getProps2 = nullptr;
    PFN_vkGetPhysicalDeviceImageFormatProperties2 getImgFmtProps2 = nullptr;
    PFN_vkGetPhysicalDeviceExternalSemaphoreProperties getExtSemProps = nullptr;
    PFN_vkCreateDevice createDevice = nullptr;
    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
};

struct ImgMeta {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t bpp = 4;
    bool writable = false;
};

struct DeviceInfo {
    VkPhysicalDevice phys = VK_NULL_HANDLE;
    uint32_t memTypeBits = 0x1;
    uint32_t hostVisibleMemType = 0;
    uint32_t queueFamilyIndex = 0;
    VkQueue cachedQueue = VK_NULL_HANDLE;

    PFN_vkGetDeviceProcAddr getDeviceProcAddr = nullptr;
    PFN_vkDestroyDevice destroyDevice = nullptr;
    PFN_vkGetDeviceQueue getDeviceQueue = nullptr;
    PFN_vkGetDeviceQueue2 getDeviceQueue2 = nullptr;
    PFN_vkCmdBeginRenderPass cmdBeginRenderPass = nullptr;
    PFN_vkQueueSubmit queueSubmit = nullptr;
    PFN_vkQueueWaitIdle queueWaitIdle = nullptr;
    PFN_vkCreateImage createImage = nullptr;
    PFN_vkDestroyImage destroyImage = nullptr;
    PFN_vkGetImageMemoryRequirements getImageMemReqs = nullptr;
    PFN_vkGetImageSubresourceLayout getImageSubresourceLayout = nullptr;
    PFN_vkBindImageMemory bindImageMemory = nullptr;
    PFN_vkBindImageMemory2 bindImageMemory2 = nullptr;
    PFN_vkAllocateMemory allocateMemory = nullptr;
    PFN_vkFreeMemory freeMemory = nullptr;
    PFN_vkMapMemory mapMemory = nullptr;
    PFN_vkUnmapMemory unmapMemory = nullptr;
    PFN_vkCreateBuffer createBuffer = nullptr;
    PFN_vkDestroyBuffer destroyBuffer = nullptr;
    PFN_vkGetBufferMemoryRequirements getBufferMemReqs = nullptr;
    PFN_vkBindBufferMemory bindBufferMemory = nullptr;
    PFN_vkCreateCommandPool createCommandPool = nullptr;
    PFN_vkDestroyCommandPool destroyCommandPool = nullptr;
    PFN_vkAllocateCommandBuffers allocateCommandBuffers = nullptr;
    PFN_vkResetCommandBuffer resetCommandBuffer = nullptr;
    PFN_vkBeginCommandBuffer beginCommandBuffer = nullptr;
    PFN_vkEndCommandBuffer endCommandBuffer = nullptr;
    PFN_vkCmdPipelineBarrier cmdPipelineBarrier = nullptr;
    PFN_vkCmdPipelineBarrier2 cmdPipelineBarrier2 = nullptr;
    PFN_vkCreateRenderPass createRenderPass = nullptr;
    PFN_vkCreateRenderPass2 createRenderPass2 = nullptr;
    PFN_vkCmdCopyBufferToImage cmdCopyBufferToImage = nullptr;
    PFN_vkCmdCopyImageToBuffer cmdCopyImageToBuffer = nullptr;
    PFN_vkCreateImageView createImageView = nullptr;
    PFN_vkCreateSamplerYcbcrConversion createYcbcr = nullptr;
    PFN_vkCreateSemaphore createSemaphore = nullptr;
    PFN_vkGetSemaphoreFdKHR getSemaphoreFd = nullptr;
    PFN_vkImportSemaphoreFdKHR importSemaphoreFd = nullptr;
    PFN_vkDeviceWaitIdle deviceWaitIdle = nullptr;
    PFN_vkWaitForFences waitForFences = nullptr;

    VkCommandPool copyPool = VK_NULL_HANDLE;
    VkCommandBuffer copyCmd = VK_NULL_HANDLE;
    VkBuffer sharedStagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory sharedStagingMem = VK_NULL_HANDLE;
    void *sharedStagingPtr = nullptr;
    VkDeviceSize sharedStagingSize = 0;

    std::unordered_map<VkImage, VkDeviceMemory> ownedImageMem;
    std::unordered_map<VkImage, VkAllocationCallbacks> ownedImageAllocators;
    std::unordered_map<VkImage, ImgMeta> imgDims;
    std::unordered_map<VkDeviceMemory, struct OH_NativeBuffer *> memToNativeBuf;
    std::unordered_map<VkDeviceMemory, std::pair<void *, size_t>> memToMapped;
    std::unordered_map<VkImage, SyncedBuffer> imgSynced;
    std::unordered_map<VkDeviceMemory, SyncedBuffer> memSynced;
    struct PooledNbMem {
        VkDeviceMemory mem = VK_NULL_HANDLE;
        VkDeviceSize allocSize = 0;
        void *nbPtr = nullptr;
        size_t nbSize = 0;
        uint64_t inoKey = 0;
        uint32_t boundImages = 0;
        bool freeRequested = false;
    };
    std::unordered_map<uint64_t, PooledNbMem> inoToPool;
    std::unordered_map<VkDeviceMemory, uint64_t> poolMemToIno;
    std::unordered_map<VkImage, VkDeviceMemory> imgToPoolMem;
    std::unordered_set<VkDeviceMemory> pooledMems;
};

std::unordered_map<VkInstance, InstanceInfo> g_instances;
std::unordered_map<VkPhysicalDevice, VkInstance> g_physToInst;
std::unordered_map<VkDevice, DeviceInfo> g_devices;
std::unordered_map<VkQueue, VkDevice> g_queueToDev;

InstanceInfo *FindInstanceByPhys(VkPhysicalDevice phys) {
    auto it = g_physToInst.find(phys);
    if (it == g_physToInst.end()) return nullptr;
    auto it2 = g_instances.find(it->second);
    return it2 == g_instances.end() ? nullptr : &it2->second;
}

template <typename Fn>
Fn GetSwInstFn(VkInstance inst, const char *name) {
    if (!EnsureSwiftShader()) return nullptr;
    return reinterpret_cast<Fn>(g_swIcdGetInstanceProcAddr(inst, name));
}

// Forward declarations
VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wrap_GetDeviceProcAddr(VkDevice device, const char *pName);

VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateInstance(
    const VkInstanceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkInstance *pInstance) {
    if (!EnsureSwiftShader()) return VK_ERROR_INITIALIZATION_FAILED;
    auto fn = reinterpret_cast<PFN_vkCreateInstance>(
        g_swIcdGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance"));
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkInstanceCreateInfo ciCopy{};
    const VkInstanceCreateInfo *ciPtr = pCreateInfo;
    if (g_isVenus && pCreateInfo) {
        ciCopy = *pCreateInfo;
        ciCopy.flags &= ~0x80000000u;
        const auto *cur = static_cast<const VkBaseInStructure *>(ciCopy.pNext);
        while (cur && IsPrivateOhosStype(cur->sType)) {
            cur = cur->pNext;
        }
        ciCopy.pNext = cur;
        ciPtr = &ciCopy;
    }
    VkResult res = fn(ciPtr, pAllocator, pInstance);
    if (g_isVenus) {
        fprintf(stderr, "hmos7-vk: CreateInstance res=%d\n", int(res));
        VkAppLog("CreateInstance res=%d", int(res));
    }
    if (res != VK_SUCCESS || !pInstance || !*pInstance) return res;

    InstanceInfo info;
    info.destroyInstance = GetSwInstFn<PFN_vkDestroyInstance>(*pInstance, "vkDestroyInstance");
    info.enumPhys = GetSwInstFn<PFN_vkEnumeratePhysicalDevices>(*pInstance, "vkEnumeratePhysicalDevices");
    info.enumDevExt = GetSwInstFn<PFN_vkEnumerateDeviceExtensionProperties>(*pInstance, "vkEnumerateDeviceExtensionProperties");
    info.getFeatures = GetSwInstFn<PFN_vkGetPhysicalDeviceFeatures>(*pInstance, "vkGetPhysicalDeviceFeatures");
    info.getFeatures2 = GetSwInstFn<PFN_vkGetPhysicalDeviceFeatures2>(*pInstance, "vkGetPhysicalDeviceFeatures2");
    if (!info.getFeatures2)
        info.getFeatures2 = GetSwInstFn<PFN_vkGetPhysicalDeviceFeatures2>(*pInstance, "vkGetPhysicalDeviceFeatures2KHR");
    info.getFmtProps = GetSwInstFn<PFN_vkGetPhysicalDeviceFormatProperties>(*pInstance, "vkGetPhysicalDeviceFormatProperties");
    info.getFmtProps2 = GetSwInstFn<PFN_vkGetPhysicalDeviceFormatProperties2>(*pInstance, "vkGetPhysicalDeviceFormatProperties2");
    if (!info.getFmtProps2)
        info.getFmtProps2 = GetSwInstFn<PFN_vkGetPhysicalDeviceFormatProperties2>(*pInstance, "vkGetPhysicalDeviceFormatProperties2KHR");
    info.getMemProps = GetSwInstFn<PFN_vkGetPhysicalDeviceMemoryProperties>(*pInstance, "vkGetPhysicalDeviceMemoryProperties");
    info.getProps2 = GetSwInstFn<PFN_vkGetPhysicalDeviceProperties2>(*pInstance, "vkGetPhysicalDeviceProperties2");
    if (!info.getProps2)
        info.getProps2 = GetSwInstFn<PFN_vkGetPhysicalDeviceProperties2>(*pInstance, "vkGetPhysicalDeviceProperties2KHR");
    info.getImgFmtProps2 = GetSwInstFn<PFN_vkGetPhysicalDeviceImageFormatProperties2>(*pInstance, "vkGetPhysicalDeviceImageFormatProperties2");
    if (!info.getImgFmtProps2)
        info.getImgFmtProps2 = GetSwInstFn<PFN_vkGetPhysicalDeviceImageFormatProperties2>(*pInstance, "vkGetPhysicalDeviceImageFormatProperties2KHR");
    info.getExtSemProps = GetSwInstFn<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(*pInstance, "vkGetPhysicalDeviceExternalSemaphoreProperties");
    if (!info.getExtSemProps)
        info.getExtSemProps = GetSwInstFn<PFN_vkGetPhysicalDeviceExternalSemaphoreProperties>(*pInstance, "vkGetPhysicalDeviceExternalSemaphorePropertiesKHR");
    info.createDevice = GetSwInstFn<PFN_vkCreateDevice>(*pInstance, "vkCreateDevice");
    info.getDeviceProcAddr = GetSwInstFn<PFN_vkGetDeviceProcAddr>(*pInstance, "vkGetDeviceProcAddr");

    std::lock_guard<std::mutex> lk(g_mu);
    g_instances[*pInstance] = info;
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL wrap_DestroyInstance(
    VkInstance instance, const VkAllocationCallbacks *pAllocator) {
    PFN_vkDestroyInstance fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_instances.find(instance);
        if (it != g_instances.end()) {
            fn = it->second.destroyInstance;
            g_instances.erase(it);
        }
        for (auto pit = g_physToInst.begin(); pit != g_physToInst.end(); ) {
            if (pit->second == instance) pit = g_physToInst.erase(pit);
            else ++pit;
        }
    }
    if (fn) fn(instance, pAllocator);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_EnumeratePhysicalDevices(
    VkInstance instance, uint32_t *pPhysicalDeviceCount, VkPhysicalDevice *pPhysicalDevices) {
    PFN_vkEnumeratePhysicalDevices fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_instances.find(instance);
        if (it != g_instances.end()) fn = it->second.enumPhys;
    }
    if (!fn) fn = GetSwInstFn<PFN_vkEnumeratePhysicalDevices>(instance, "vkEnumeratePhysicalDevices");
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = fn(instance, pPhysicalDeviceCount, pPhysicalDevices);
    if ((res == VK_SUCCESS || res == VK_INCOMPLETE) && pPhysicalDevices && pPhysicalDeviceCount) {
        std::lock_guard<std::mutex> lk(g_mu);
        for (uint32_t i = 0; i < *pPhysicalDeviceCount; ++i) {
            g_physToInst[pPhysicalDevices[i]] = instance;
        }
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_EnumerateDeviceExtensionProperties(
    VkPhysicalDevice physicalDevice,
    const char *pLayerName,
    uint32_t *pPropertyCount,
    VkExtensionProperties *pProperties) {
    PFN_vkEnumerateDeviceExtensionProperties fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->enumDevExt;
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    if (pLayerName != nullptr && !g_isVenus) {
        return fn(physicalDevice, pLayerName, pPropertyCount, pProperties);
    }

    uint32_t baseCount = 0;
    VkResult res = fn(physicalDevice, pLayerName, &baseCount, nullptr);
    if (res != VK_SUCCESS) return res;
    std::vector<VkExtensionProperties> exts(baseCount);
    if (baseCount > 0) {
        res = fn(physicalDevice, pLayerName, &baseCount, exts.data());
        if (res != VK_SUCCESS && res != VK_INCOMPLETE) return res;
        exts.resize(baseCount);
    }
    auto hasExt = [&](const char *name) {
        for (const auto &e : exts)
            if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };
    auto addExt = [&](const char *name, uint32_t ver) {
        if (!hasExt(name)) {
            VkExtensionProperties ep{};
            strncpy(ep.extensionName, name, VK_MAX_EXTENSION_NAME_SIZE - 1);
            ep.specVersion = ver;
            exts.push_back(ep);
        }
    };
    if (g_isVenus) {
        exts.erase(std::remove_if(exts.begin(), exts.end(), [](const VkExtensionProperties &e) {
            return strcmp(e.extensionName, "VK_EXT_texture_compression_astc_hdr") == 0 ||
                   strcmp(e.extensionName, "VK_EXT_astc_decode_mode") == 0;
        }), exts.end());
    }
    if (pLayerName == nullptr) {
        addExt(VK_OHOS_EXTERNAL_MEMORY_EXTENSION_NAME, VK_OHOS_EXTERNAL_MEMORY_SPEC_VERSION);
        addExt(VK_OHOS_NATIVE_BUFFER_EXTENSION_NAME, VK_OHOS_NATIVE_BUFFER_SPEC_VERSION);
        if (g_isVenus) {
            addExt(VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME, 1);
            addExt(VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME, 1);
        }
    }

    if (!pProperties) {
        *pPropertyCount = static_cast<uint32_t>(exts.size());
        return VK_SUCCESS;
    }
    uint32_t toCopy = std::min<uint32_t>(*pPropertyCount, static_cast<uint32_t>(exts.size()));
    memcpy(pProperties, exts.data(), toCopy * sizeof(VkExtensionProperties));
    *pPropertyCount = toCopy;
    return toCopy < exts.size() ? VK_INCOMPLETE : VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL wrap_GetPhysicalDeviceFeatures(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures *pFeatures) {
    PFN_vkGetPhysicalDeviceFeatures fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->getFeatures;
    }
    if (fn) fn(physicalDevice, pFeatures);
    if (g_isVenus && pFeatures) {
        pFeatures->textureCompressionASTC_LDR = VK_FALSE;
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_GetPhysicalDeviceFeatures2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceFeatures2 *pFeatures) {
    PFN_vkGetPhysicalDeviceFeatures2 fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->getFeatures2;
    }
    if (fn) fn(physicalDevice, pFeatures);
    if (g_isVenus && pFeatures) {
        pFeatures->features.textureCompressionASTC_LDR = VK_FALSE;
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_GetPhysicalDeviceFormatProperties(
    VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties *pFormatProperties) {
    if (g_isVenus && IsAstcFormat(format)) {
        if (pFormatProperties) memset(pFormatProperties, 0, sizeof(*pFormatProperties));
        return;
    }
    PFN_vkGetPhysicalDeviceFormatProperties fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->getFmtProps;
    }
    if (fn) fn(physicalDevice, format, pFormatProperties);
}

VKAPI_ATTR void VKAPI_CALL wrap_GetPhysicalDeviceFormatProperties2(
    VkPhysicalDevice physicalDevice, VkFormat format, VkFormatProperties2 *pFormatProperties) {
    if (g_isVenus && IsAstcFormat(format)) {
        if (pFormatProperties) memset(&pFormatProperties->formatProperties, 0, sizeof(pFormatProperties->formatProperties));
        return;
    }
    PFN_vkGetPhysicalDeviceFormatProperties2 fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->getFmtProps2;
    }
    if (fn) fn(physicalDevice, format, pFormatProperties);
}

VKAPI_ATTR void VKAPI_CALL wrap_GetPhysicalDeviceProperties2(
    VkPhysicalDevice physicalDevice, VkPhysicalDeviceProperties2 *pProperties) {
    PFN_vkGetPhysicalDeviceProperties2 fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->getProps2;
    }
    if (fn) fn(physicalDevice, pProperties);
    if (!pProperties) return;
    for (auto *cur = static_cast<VkBaseOutStructure *>(pProperties->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENTATION_PROPERTIES_OHOS) {
            auto *pp = reinterpret_cast<VkPhysicalDevicePresentationPropertiesOHOS *>(cur);
            pp->sharedImage = VK_FALSE;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_GetPhysicalDeviceImageFormatProperties2(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceImageFormatInfo2 *pImageFormatInfo,
    VkImageFormatProperties2 *pImageFormatProperties) {
    PFN_vkGetPhysicalDeviceImageFormatProperties2 fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->getImgFmtProps2;
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;

    VkPhysicalDeviceImageFormatInfo2 infoCopy = *pImageFormatInfo;
    if (g_isVenus && IsAstcFormat(infoCopy.format)) return VK_ERROR_FORMAT_NOT_SUPPORTED;
    VkPhysicalDeviceExternalImageFormatInfo extInfoCopy{};
    bool isOhosExt = false;
    for (auto *cur = static_cast<const VkBaseInStructure *>(pImageFormatInfo->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_IMAGE_FORMAT_INFO) {
            auto *ei = reinterpret_cast<const VkPhysicalDeviceExternalImageFormatInfo *>(cur);
            if (ei->handleType & OHOS_HANDLE_BITS) {
                isOhosExt = true;
                if (!g_isVenus) {
                    extInfoCopy = *ei;
                    extInfoCopy.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
                    extInfoCopy.pNext = nullptr;
                    infoCopy.pNext = &extInfoCopy;
                    infoCopy.tiling = VK_IMAGE_TILING_LINEAR;
                } else {
                    infoCopy.pNext = nullptr;
                    infoCopy.tiling = VK_IMAGE_TILING_OPTIMAL;
                }
            }
        }
    }

    VkImageFormatProperties2 outCopy{};
    outCopy.sType = VK_STRUCTURE_TYPE_IMAGE_FORMAT_PROPERTIES_2;
    VkExternalImageFormatProperties extOut{};
    extOut.sType = VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES;
    if (isOhosExt) outCopy.pNext = &extOut;

    VkResult res = fn(physicalDevice, &infoCopy, isOhosExt ? &outCopy : pImageFormatProperties);
    if (res != VK_SUCCESS) return res;

    if (isOhosExt && pImageFormatProperties) {
        pImageFormatProperties->imageFormatProperties = outCopy.imageFormatProperties;
        for (auto *cur = static_cast<VkBaseOutStructure *>(pImageFormatProperties->pNext); cur; cur = cur->pNext) {
            if (cur->sType == VK_STRUCTURE_TYPE_EXTERNAL_IMAGE_FORMAT_PROPERTIES) {
                auto *e = reinterpret_cast<VkExternalImageFormatProperties *>(cur);
                e->externalMemoryProperties.externalMemoryFeatures =
                    VK_EXTERNAL_MEMORY_FEATURE_DEDICATED_ONLY_BIT |
                    VK_EXTERNAL_MEMORY_FEATURE_IMPORTABLE_BIT;
                e->externalMemoryProperties.exportFromImportedHandleTypes = 0;
                e->externalMemoryProperties.compatibleHandleTypes = OHOS_HANDLE_BIT_NEW;
            } else if (cur->sType == VK_STRUCTURE_TYPE_NATIVE_BUFFER_USAGE_OHOS) {
                auto *u = reinterpret_cast<VkNativeBufferUsageOHOS *>(cur);
                u->OHOSNativeBufferUsage = 0x3ULL | (1ULL << 4) | (1ULL << 6);
            }
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateDevice(
    VkPhysicalDevice physicalDevice,
    const VkDeviceCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDevice *pDevice) {
    InstanceInfo ii{};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto *ptr = FindInstanceByPhys(physicalDevice);
        if (!ptr || !ptr->createDevice) return VK_ERROR_INITIALIZATION_FAILED;
        ii = *ptr;
    }

    // Query supported SwiftShader extensions so we only enable ones SwiftShader actually exposes
    uint32_t swExtCount = 0;
    std::vector<VkExtensionProperties> swExts;
    if (ii.enumDevExt && ii.enumDevExt(physicalDevice, nullptr, &swExtCount, nullptr) == VK_SUCCESS) {
        swExts.resize(swExtCount);
        ii.enumDevExt(physicalDevice, nullptr, &swExtCount, swExts.data());
    }
    auto swSupports = [&](const char *name) {
        for (const auto &e : swExts)
            if (strcmp(e.extensionName, name) == 0) return true;
        return false;
    };

    std::vector<const char *> enabledExts;
    auto pushUnique = [&](const char *name) {
        for (const char *e : enabledExts)
            if (strcmp(e, name) == 0) return;
        enabledExts.push_back(name);
    };
    bool needExternalFd = false;
    for (uint32_t i = 0; i < pCreateInfo->enabledExtensionCount; ++i) {
        const char *name = pCreateInfo->ppEnabledExtensionNames[i];
        if (strcmp(name, VK_OHOS_EXTERNAL_MEMORY_EXTENSION_NAME) == 0 ||
            strcmp(name, VK_OHOS_NATIVE_BUFFER_EXTENSION_NAME) == 0) {
            needExternalFd = true;
            continue;
        }
        if (swSupports(name)) pushUnique(name);
    }
    if (needExternalFd) {
        const char *required[] = {
            VK_KHR_EXTERNAL_MEMORY_EXTENSION_NAME,
            VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
            VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_EXTENSION_NAME,
            VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
            VK_KHR_GET_MEMORY_REQUIREMENTS_2_EXTENSION_NAME,
            VK_KHR_DEDICATED_ALLOCATION_EXTENSION_NAME,
            VK_KHR_BIND_MEMORY_2_EXTENSION_NAME,
        };
        for (const char *r : required) {
            if (swSupports(r)) pushUnique(r);
        }
    }

    VkDeviceCreateInfo copy = *pCreateInfo;
    copy.enabledExtensionCount = static_cast<uint32_t>(enabledExts.size());
    copy.ppEnabledExtensionNames = enabledExts.empty() ? nullptr : enabledExts.data();

    std::vector<VkDeviceQueueCreateInfo> queueCopies;
    VkPhysicalDeviceFeatures enabledFeatsCopy{};
    std::vector<VkPhysicalDeviceProtectedMemoryFeatures> protCopies;
    std::vector<VkPhysicalDeviceVulkan11Features> vk11Copies;
    std::vector<VkPhysicalDeviceFeatures2> feat2Copies;
    std::vector<VkPhysicalDeviceSamplerYcbcrConversionFeatures> ycbcrCopies;
    std::vector<VkPhysicalDeviceTimelineSemaphoreFeatures> tlSemCopies;
    std::vector<VkPhysicalDeviceSynchronization2Features> sync2Copies;
    if (g_isVenus) {
        copy.flags = 0;
        if (pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos) {
            queueCopies.assign(pCreateInfo->pQueueCreateInfos,
                               pCreateInfo->pQueueCreateInfos + pCreateInfo->queueCreateInfoCount);
            for (auto &q : queueCopies) {
                q.flags &= ~VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
            }
            copy.pQueueCreateInfos = queueCopies.data();
        }
        VkPhysicalDeviceFeatures availFeats{};
        bool haveAvailFeats = false;
        if (ii.getFeatures) {
            ii.getFeatures(physicalDevice, &availFeats);
            haveAvailFeats = true;
        }
        if (copy.pEnabledFeatures != nullptr && haveAvailFeats) {
            enabledFeatsCopy = *copy.pEnabledFeatures;
            IntersectFeatures(enabledFeatsCopy, availFeats);
            enabledFeatsCopy.textureCompressionASTC_LDR = VK_FALSE;
            copy.pEnabledFeatures = &enabledFeatsCopy;
        }

        static bool loggedPNext = false;
        // First pass: count copies needed so vector reallocations never invalidate links
        std::vector<const VkBaseInStructure *> nodes;
        for (auto *cur = static_cast<const VkBaseInStructure *>(pCreateInfo->pNext); cur; cur = cur->pNext) {
            if (!loggedPNext) {
                fprintf(stderr, "hmos7-vk: CreateDevice pNext sType=%u (0x%x)\n",
                        static_cast<unsigned>(cur->sType), static_cast<unsigned>(cur->sType));
            }
            if (IsPrivateOhosStype(cur->sType)) continue;
            if (static_cast<unsigned>(cur->sType) == 48u) continue; // VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO
            nodes.push_back(cur);
        }
        loggedPNext = true;

        protCopies.reserve(nodes.size());
        vk11Copies.reserve(nodes.size());
        feat2Copies.reserve(nodes.size());
        ycbcrCopies.reserve(nodes.size());
        tlSemCopies.reserve(nodes.size());
        sync2Copies.reserve(nodes.size());

        VkBaseOutStructure *head = nullptr;
        VkBaseOutStructure *tail = nullptr;
        auto appendNode = [&](VkBaseOutStructure *n) {
            n->pNext = nullptr;
            if (!head) head = n;
            else tail->pNext = n;
            tail = n;
        };

        for (size_t i = 0; i < nodes.size(); ++i) {
            const auto *cur = nodes[i];
            if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES) {
                protCopies.push_back(*reinterpret_cast<const VkPhysicalDeviceProtectedMemoryFeatures *>(cur));
                protCopies.back().protectedMemory = VK_FALSE;
                appendNode(reinterpret_cast<VkBaseOutStructure *>(&protCopies.back()));
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES) {
                vk11Copies.push_back(*reinterpret_cast<const VkPhysicalDeviceVulkan11Features *>(cur));
                vk11Copies.back().protectedMemory = VK_FALSE;
                appendNode(reinterpret_cast<VkBaseOutStructure *>(&vk11Copies.back()));
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) {
                feat2Copies.push_back(*reinterpret_cast<const VkPhysicalDeviceFeatures2 *>(cur));
                if (haveAvailFeats) {
                    IntersectFeatures(feat2Copies.back().features, availFeats);
                }
                feat2Copies.back().features.textureCompressionASTC_LDR = VK_FALSE;
                appendNode(reinterpret_cast<VkBaseOutStructure *>(&feat2Copies.back()));
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES) {
                ycbcrCopies.push_back(*reinterpret_cast<const VkPhysicalDeviceSamplerYcbcrConversionFeatures *>(cur));
                appendNode(reinterpret_cast<VkBaseOutStructure *>(&ycbcrCopies.back()));
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES) {
                tlSemCopies.push_back(*reinterpret_cast<const VkPhysicalDeviceTimelineSemaphoreFeatures *>(cur));
                appendNode(reinterpret_cast<VkBaseOutStructure *>(&tlSemCopies.back()));
            } else if (cur->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES) {
                sync2Copies.push_back(*reinterpret_cast<const VkPhysicalDeviceSynchronization2Features *>(cur));
                appendNode(reinterpret_cast<VkBaseOutStructure *>(&sync2Copies.back()));
            } else {
                fprintf(stderr, "hmos7-vk: CreateDevice skipping intermediate pNext sType=%u (0x%x)\n",
                        static_cast<unsigned>(cur->sType), static_cast<unsigned>(cur->sType));
            }
        }
        copy.pNext = head;
    }

    VkResult res = ii.createDevice(physicalDevice, &copy, pAllocator, pDevice);
    if (g_isVenus && res == VK_ERROR_FEATURE_NOT_PRESENT) {
        VkBaseOutStructure *rHead = nullptr;
        VkBaseOutStructure *rTail = nullptr;
        auto appendR = [&](VkBaseOutStructure *n) {
            n->pNext = nullptr;
            if (!rHead) rHead = n;
            else rTail->pNext = n;
            rTail = n;
        };
        for (auto &f : feat2Copies) appendR(reinterpret_cast<VkBaseOutStructure *>(&f));
        for (auto &y : ycbcrCopies) appendR(reinterpret_cast<VkBaseOutStructure *>(&y));
        for (auto &p : protCopies) appendR(reinterpret_cast<VkBaseOutStructure *>(&p));
        for (auto &v : vk11Copies) appendR(reinterpret_cast<VkBaseOutStructure *>(&v));
        copy.pNext = rHead;
        res = ii.createDevice(physicalDevice, &copy, pAllocator, pDevice);
    }
    if (g_isVenus) {
        fprintf(stderr, "hmos7-vk: CreateDevice res=%d exts=%zu queues=%u\n",
                int(res), enabledExts.size(), copy.queueCreateInfoCount);
    }
    if (res != VK_SUCCESS || !pDevice || !*pDevice) return res;

    DeviceInfo di{};
    di.phys = physicalDevice;
    di.getDeviceProcAddr = ii.getDeviceProcAddr;
    if (pCreateInfo->queueCreateInfoCount > 0 && pCreateInfo->pQueueCreateInfos) {
        di.queueFamilyIndex = pCreateInfo->pQueueCreateInfos[0].queueFamilyIndex;
    }
    if (ii.getMemProps) {
        VkPhysicalDeviceMemoryProperties mp{};
        ii.getMemProps(physicalDevice, &mp);
        uint32_t bits = 0;
        for (uint32_t i = 0; i < mp.memoryTypeCount; ++i) {
            bits |= (1u << i);
            if ((mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) &&
                di.hostVisibleMemType == 0) {
                di.hostVisibleMemType = i;
            }
        }
        if (bits) di.memTypeBits = bits;
    }

    auto gdpa = [&](const char *name) { return ii.getDeviceProcAddr(*pDevice, name); };
    di.destroyDevice = reinterpret_cast<PFN_vkDestroyDevice>(gdpa("vkDestroyDevice"));
    di.getDeviceQueue = reinterpret_cast<PFN_vkGetDeviceQueue>(gdpa("vkGetDeviceQueue"));
    di.getDeviceQueue2 = reinterpret_cast<PFN_vkGetDeviceQueue2>(gdpa("vkGetDeviceQueue2"));
    di.cmdBeginRenderPass = reinterpret_cast<PFN_vkCmdBeginRenderPass>(gdpa("vkCmdBeginRenderPass"));
    if (g_isVenus && di.cmdBeginRenderPass) {
        g_venusCmdBeginRenderPass = di.cmdBeginRenderPass;
    }
    di.queueSubmit = reinterpret_cast<PFN_vkQueueSubmit>(gdpa("vkQueueSubmit"));
    di.queueWaitIdle = reinterpret_cast<PFN_vkQueueWaitIdle>(gdpa("vkQueueWaitIdle"));
    di.createImage = reinterpret_cast<PFN_vkCreateImage>(gdpa("vkCreateImage"));
    di.destroyImage = reinterpret_cast<PFN_vkDestroyImage>(gdpa("vkDestroyImage"));
    di.getImageMemReqs = reinterpret_cast<PFN_vkGetImageMemoryRequirements>(gdpa("vkGetImageMemoryRequirements"));
    di.getImageSubresourceLayout = reinterpret_cast<PFN_vkGetImageSubresourceLayout>(gdpa("vkGetImageSubresourceLayout"));
    di.bindImageMemory = reinterpret_cast<PFN_vkBindImageMemory>(gdpa("vkBindImageMemory"));
    di.bindImageMemory2 = reinterpret_cast<PFN_vkBindImageMemory2>(gdpa("vkBindImageMemory2"));
    if (!di.bindImageMemory2)
        di.bindImageMemory2 = reinterpret_cast<PFN_vkBindImageMemory2>(gdpa("vkBindImageMemory2KHR"));
    di.allocateMemory = reinterpret_cast<PFN_vkAllocateMemory>(gdpa("vkAllocateMemory"));
    di.freeMemory = reinterpret_cast<PFN_vkFreeMemory>(gdpa("vkFreeMemory"));
    di.mapMemory = reinterpret_cast<PFN_vkMapMemory>(gdpa("vkMapMemory"));
    di.unmapMemory = reinterpret_cast<PFN_vkUnmapMemory>(gdpa("vkUnmapMemory"));
    di.createBuffer = reinterpret_cast<PFN_vkCreateBuffer>(gdpa("vkCreateBuffer"));
    di.destroyBuffer = reinterpret_cast<PFN_vkDestroyBuffer>(gdpa("vkDestroyBuffer"));
    di.getBufferMemReqs = reinterpret_cast<PFN_vkGetBufferMemoryRequirements>(gdpa("vkGetBufferMemoryRequirements"));
    di.bindBufferMemory = reinterpret_cast<PFN_vkBindBufferMemory>(gdpa("vkBindBufferMemory"));
    di.createCommandPool = reinterpret_cast<PFN_vkCreateCommandPool>(gdpa("vkCreateCommandPool"));
    di.destroyCommandPool = reinterpret_cast<PFN_vkDestroyCommandPool>(gdpa("vkDestroyCommandPool"));
    di.allocateCommandBuffers = reinterpret_cast<PFN_vkAllocateCommandBuffers>(gdpa("vkAllocateCommandBuffers"));
    di.resetCommandBuffer = reinterpret_cast<PFN_vkResetCommandBuffer>(gdpa("vkResetCommandBuffer"));
    di.beginCommandBuffer = reinterpret_cast<PFN_vkBeginCommandBuffer>(gdpa("vkBeginCommandBuffer"));
    di.endCommandBuffer = reinterpret_cast<PFN_vkEndCommandBuffer>(gdpa("vkEndCommandBuffer"));
    di.cmdPipelineBarrier = reinterpret_cast<PFN_vkCmdPipelineBarrier>(gdpa("vkCmdPipelineBarrier"));
    if (g_isVenus && di.cmdPipelineBarrier) g_venusCmdPipelineBarrier = di.cmdPipelineBarrier;
    di.cmdPipelineBarrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(gdpa("vkCmdPipelineBarrier2"));
    if (!di.cmdPipelineBarrier2)
        di.cmdPipelineBarrier2 = reinterpret_cast<PFN_vkCmdPipelineBarrier2>(gdpa("vkCmdPipelineBarrier2KHR"));
    if (g_isVenus && di.cmdPipelineBarrier2) g_venusCmdPipelineBarrier2 = di.cmdPipelineBarrier2;
    di.createRenderPass = reinterpret_cast<PFN_vkCreateRenderPass>(gdpa("vkCreateRenderPass"));
    di.createRenderPass2 = reinterpret_cast<PFN_vkCreateRenderPass2>(gdpa("vkCreateRenderPass2"));
    if (!di.createRenderPass2)
        di.createRenderPass2 = reinterpret_cast<PFN_vkCreateRenderPass2>(gdpa("vkCreateRenderPass2KHR"));
    di.cmdCopyBufferToImage = reinterpret_cast<PFN_vkCmdCopyBufferToImage>(gdpa("vkCmdCopyBufferToImage"));
    di.cmdCopyImageToBuffer = reinterpret_cast<PFN_vkCmdCopyImageToBuffer>(gdpa("vkCmdCopyImageToBuffer"));
    di.createImageView = reinterpret_cast<PFN_vkCreateImageView>(gdpa("vkCreateImageView"));
    di.createYcbcr = reinterpret_cast<PFN_vkCreateSamplerYcbcrConversion>(gdpa("vkCreateSamplerYcbcrConversion"));
    if (!di.createYcbcr)
        di.createYcbcr = reinterpret_cast<PFN_vkCreateSamplerYcbcrConversion>(gdpa("vkCreateSamplerYcbcrConversionKHR"));
    di.createSemaphore = reinterpret_cast<PFN_vkCreateSemaphore>(gdpa("vkCreateSemaphore"));
    di.getSemaphoreFd = reinterpret_cast<PFN_vkGetSemaphoreFdKHR>(gdpa("vkGetSemaphoreFdKHR"));
    di.importSemaphoreFd = reinterpret_cast<PFN_vkImportSemaphoreFdKHR>(gdpa("vkImportSemaphoreFdKHR"));
    di.deviceWaitIdle = reinterpret_cast<PFN_vkDeviceWaitIdle>(gdpa("vkDeviceWaitIdle"));
    di.waitForFences = reinterpret_cast<PFN_vkWaitForFences>(gdpa("vkWaitForFences"));

    if (di.getDeviceQueue) {
        di.getDeviceQueue(*pDevice, di.queueFamilyIndex, 0, &di.cachedQueue);
    }
    if (g_isVenus && di.createCommandPool && di.allocateCommandBuffers) {
        VkCommandPoolCreateInfo cpci{};
        cpci.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        cpci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT |
                     VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
        cpci.queueFamilyIndex = di.queueFamilyIndex;
        if (di.createCommandPool(*pDevice, &cpci, nullptr, &di.copyPool) == VK_SUCCESS) {
            VkCommandBufferAllocateInfo cbai{};
            cbai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
            cbai.commandPool = di.copyPool;
            cbai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
            cbai.commandBufferCount = 1;
            di.allocateCommandBuffers(*pDevice, &cbai, &di.copyCmd);
        }
    }

    std::lock_guard<std::mutex> lk(g_mu);
    if (di.cachedQueue) g_queueToDev[di.cachedQueue] = *pDevice;
    g_devices[*pDevice] = std::move(di);
    VkAppLog("CreateDevice OK dev=%p venus=%d hostMem=%u qFam=%u",
             (void *)*pDevice, int(g_isVenus), di.hostVisibleMemType, di.queueFamilyIndex);
    return VK_SUCCESS;
}

VKAPI_ATTR void VKAPI_CALL wrap_DestroyDevice(
    VkDevice device, const VkAllocationCallbacks *pAllocator) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    DeviceInfo di{};
    bool found = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            di = std::move(it->second);
            g_devices.erase(it);
            found = true;
        }
        for (auto qit = g_queueToDev.begin(); qit != g_queueToDev.end(); ) {
            if (qit->second == device) qit = g_queueToDev.erase(qit);
            else ++qit;
        }
    }
    if (found) {
        const auto &nb = GetNativeBufferApi();
        if (di.deviceWaitIdle) di.deviceWaitIdle(device);
        for (const auto &kv : di.ownedImageMem) {
            auto alloc = di.ownedImageAllocators.find(kv.first);
            const VkAllocationCallbacks *callbacks =
                alloc == di.ownedImageAllocators.end() ? nullptr : &alloc->second;
            if (di.destroyImage) di.destroyImage(device, kv.first, callbacks);
            if (di.freeMemory) di.freeMemory(device, kv.second, callbacks);
        }
        for (auto &kv : di.memSynced) {
            if (g_isVenus) {
                if (kv.second.stagingMem) {
                    if (di.unmapMemory) di.unmapMemory(device, kv.second.stagingMem);
                    if (di.freeMemory) di.freeMemory(device, kv.second.stagingMem, pAllocator);
                }
                if (kv.second.stagingBuf && di.destroyBuffer) {
                    di.destroyBuffer(device, kv.second.stagingBuf, pAllocator);
                }
            } else if (di.unmapMemory) {
                di.unmapMemory(device, kv.first);
            }
            if (kv.second.nbPtr && kv.second.nbPtr != MAP_FAILED) munmap(kv.second.nbPtr, kv.second.nbSize);
        }
        if (di.sharedStagingMem && di.unmapMemory) di.unmapMemory(device, di.sharedStagingMem);
        if (di.sharedStagingBuf && di.destroyBuffer) di.destroyBuffer(device, di.sharedStagingBuf, nullptr);
        if (di.sharedStagingMem && di.freeMemory) di.freeMemory(device, di.sharedStagingMem, nullptr);
        if (di.copyPool && di.destroyCommandPool) {
            di.destroyCommandPool(device, di.copyPool, nullptr);
        }
        for (VkDeviceMemory m : di.pooledMems) {
            if (di.freeMemory) di.freeMemory(device, m, nullptr);
        }
        if (di.destroyDevice) di.destroyDevice(device, pAllocator);
        for (auto &kv : di.memToNativeBuf) {
            if (kv.second && nb.unref) nb.unref(kv.second);
        }
        for (auto &kv : di.memToMapped) {
            if (kv.second.first && kv.second.first != MAP_FAILED) munmap(kv.second.first, kv.second.second);
        }
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_GetDeviceQueue(
    VkDevice device, uint32_t queueFamilyIndex, uint32_t queueIndex, VkQueue *pQueue) {
    PFN_vkGetDeviceQueue fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.getDeviceQueue;
    }
    if (!fn) return;
    fn(device, queueFamilyIndex, queueIndex, pQueue);
    if (pQueue && *pQueue) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_queueToDev[*pQueue] = device;
        auto it = g_devices.find(device);
        if (it != g_devices.end() && !it->second.cachedQueue) {
            it->second.cachedQueue = *pQueue;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_GetDeviceQueue2(
    VkDevice device, const VkDeviceQueueInfo2 *pQueueInfo, VkQueue *pQueue) {
    if (!pQueueInfo || !pQueue) return;
    PFN_vkGetDeviceQueue2 fn2 = nullptr;
    PFN_vkGetDeviceQueue fn1 = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            fn2 = it->second.getDeviceQueue2;
            fn1 = it->second.getDeviceQueue;
        }
    }
    VkDeviceQueueInfo2 qi = *pQueueInfo;
    if (g_isVenus) {
        qi.flags &= ~VK_DEVICE_QUEUE_CREATE_PROTECTED_BIT;
    }
    if (fn2) {
        fn2(device, &qi, pQueue);
    } else if (fn1) {
        fn1(device, qi.queueFamilyIndex, qi.queueIndex, pQueue);
    }
    if (*pQueue) {
        std::lock_guard<std::mutex> lk(g_mu);
        g_queueToDev[*pQueue] = device;
        auto it = g_devices.find(device);
        if (it != g_devices.end() && !it->second.cachedQueue) {
            it->second.cachedQueue = *pQueue;
        }
    }
}

VKAPI_ATTR void VKAPI_CALL wrap_CmdBeginRenderPass(
    VkCommandBuffer commandBuffer,
    const VkRenderPassBeginInfo *pRenderPassBegin,
    VkSubpassContents contents) {
    PFN_vkCmdBeginRenderPass fn = g_venusCmdBeginRenderPass;
    if (!fn) return;
    if (g_isVenus && pRenderPassBegin && pRenderPassBegin->pNext) {
        const auto *cur = static_cast<const VkBaseInStructure *>(pRenderPassBegin->pNext);
        if (IsPrivateOhosStype(cur->sType)) {
            VkRenderPassBeginInfo rb = *pRenderPassBegin;
            while (cur && IsPrivateOhosStype(cur->sType)) {
                cur = cur->pNext;
            }
            rb.pNext = cur;
            fn(commandBuffer, &rb, contents);
            return;
        }
    }
    fn(commandBuffer, pRenderPassBegin, contents);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_GetNativeBufferPropertiesOHOS(
    VkDevice device,
    const struct OH_NativeBuffer *buffer,
    VkNativeBufferPropertiesOHOS *pProperties) {
    if (!buffer || !pProperties) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    const auto &nb = GetNativeBufferApi();
    if (!nb.getHandle) {
        fprintf(stderr, "hmos7-vk-sw: OH_NativeBuffer_GetBufferHandle missing\n");
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    const OhosBufferHandle *h = nb.getHandle(buffer);
    if (!h || h->fd < 0 || h->size <= 0) {
        fprintf(stderr, "hmos7-vk-sw: GetNBProps invalid h=%p fd=%d size=%d\n",
                (const void *)h, h ? h->fd : -1, h ? h->size : -1);
        return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    }
    static int nbLogCnt = 0;
    if (nbLogCnt++ < 25) {
        fprintf(stderr, "hmos7-vk-sw: GetNBProps %dx%d fmt=%d stride=%d size=%d fd=%d\n",
                h->width, h->height, h->format, h->stride, h->size, h->fd);
    }

    uint32_t memBits = 0x1;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) memBits = it->second.memTypeBits;
    }
    VkDeviceSize nbAllocSz = static_cast<VkDeviceSize>(h->size);
    if (g_isVenus) {
        nbAllocSz = ((nbAllocSz + nbAllocSz / 4 + 0x100000ULL) + 0xFFFFULL) & ~0xFFFFULL;
    }
    pProperties->allocationSize = nbAllocSz;
    pProperties->memoryTypeBits = memBits;

    for (auto *cur = static_cast<VkBaseOutStructure *>(pProperties->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_NATIVE_BUFFER_FORMAT_PROPERTIES_OHOS) {
            auto *fp = reinterpret_cast<VkNativeBufferFormatPropertiesOHOS *>(cur);
            VkFormat vkFmt = OhosPixelFormatToVk(h->format);
            fp->format = vkFmt;
            fp->externalFormat = (vkFmt == VK_FORMAT_UNDEFINED) ? static_cast<uint64_t>(h->format) : 0;
            if (h->format == 38) {
                fp->formatFeatures = 0;
            } else {
                fp->formatFeatures =
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT |
                    VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
                    VK_FORMAT_FEATURE_TRANSFER_DST_BIT |
                    VK_FORMAT_FEATURE_BLIT_SRC_BIT |
                    VK_FORMAT_FEATURE_BLIT_DST_BIT;
                if (vkFmt == VK_FORMAT_R8G8B8A8_UNORM || vkFmt == VK_FORMAT_B8G8R8A8_UNORM ||
                    vkFmt == VK_FORMAT_R5G6B5_UNORM_PACK16) {
                    fp->formatFeatures |=
                        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
                        VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT;
                }
            }
            fp->samplerYcbcrConversionComponents = {
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
                VK_COMPONENT_SWIZZLE_IDENTITY,
            };
            bool isYuv = (h->format == 24 || h->format == 25 || h->format == 28 || h->format == 29);
            if (h->format == 25) {
                // NV21 swaps Cb/Cr vs NV12
                fp->samplerYcbcrConversionComponents.r = VK_COMPONENT_SWIZZLE_B;
                fp->samplerYcbcrConversionComponents.b = VK_COMPONENT_SWIZZLE_R;
            }
            fp->suggestedYcbcrModel = isYuv
                ? VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709
                : VK_SAMPLER_YCBCR_MODEL_CONVERSION_RGB_IDENTITY;
            fp->suggestedYcbcrRange = isYuv
                ? VK_SAMPLER_YCBCR_RANGE_ITU_NARROW
                : VK_SAMPLER_YCBCR_RANGE_ITU_FULL;
            fp->suggestedXChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN;
            fp->suggestedYChromaOffset = VK_CHROMA_LOCATION_COSITED_EVEN;
        }
    }
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_GetMemoryNativeBufferOHOS(
    VkDevice device,
    const VkMemoryGetNativeBufferInfoOHOS *pInfo,
    struct OH_NativeBuffer **pBuffer) {
    if (!pInfo || !pBuffer) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    struct OH_NativeBuffer *buf = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            auto mit = it->second.memToNativeBuf.find(pInfo->memory);
            if (mit != it->second.memToNativeBuf.end()) buf = mit->second;
        }
    }
    if (!buf) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
    const auto &nb = GetNativeBufferApi();
    if (nb.ref) nb.ref(buf);
    *pBuffer = buf;
    return VK_SUCCESS;
}

// Helper to rebuild a sanitized pNext chain without OHOS-only structs.
VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateImage(
    VkDevice device,
    const VkImageCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkImage *pImage) {
    PFN_vkCreateImage fnCreate = nullptr;
    PFN_vkAllocateMemory fnAlloc = nullptr;
    PFN_vkBindImageMemory fnBind = nullptr;
    PFN_vkGetImageMemoryRequirements fnReqs = nullptr;
    PFN_vkDestroyImage fnDestroyImg = nullptr;
    uint32_t hostMemIdx = 0;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end() || !it->second.createImage) return VK_ERROR_INITIALIZATION_FAILED;
        fnCreate = it->second.createImage;
        fnAlloc = it->second.allocateMemory;
        fnBind = it->second.bindImageMemory;
        fnReqs = it->second.getImageMemReqs;
        fnDestroyImg = it->second.destroyImage;
        hostMemIdx = it->second.hostVisibleMemType;
    }

    VkImageCreateInfo copy = *pCreateInfo;
    const VkNativeBufferOHOS *nativeBuf = nullptr;
    const VkExternalFormatOHOS *extFmt = nullptr;
    bool isOhosExternal = false;

    // Storage for rewritten pNext nodes (preserving unknown standard nodes by copying pointers)
    VkExternalMemoryImageCreateInfo rewrittenExt{};
    bool hasRewrittenExt = false;
    std::vector<const VkBaseInStructure *> keepNodes;

    for (auto *cur = static_cast<const VkBaseInStructure *>(pCreateInfo->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_NATIVE_BUFFER_OHOS) {
            nativeBuf = reinterpret_cast<const VkNativeBufferOHOS *>(cur);
            isOhosExternal = true;
        } else if (cur->sType == VK_STRUCTURE_TYPE_SWAPCHAIN_IMAGE_CREATE_INFO_OHOS) {
            isOhosExternal = true;
        } else if (cur->sType == VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_OHOS) {
            extFmt = reinterpret_cast<const VkExternalFormatOHOS *>(cur);
            isOhosExternal = true;
        } else if (cur->sType == VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO) {
            auto *em = reinterpret_cast<const VkExternalMemoryImageCreateInfo *>(cur);
            if (em->handleTypes & OHOS_HANDLE_BITS) {
                isOhosExternal = true;
                if (g_isVenus) {
                    VkExternalMemoryHandleTypeFlags rem = em->handleTypes & ~OHOS_HANDLE_BITS;
                    if (rem) {
                        rewrittenExt = *em;
                        rewrittenExt.handleTypes = rem;
                        rewrittenExt.pNext = nullptr;
                        hasRewrittenExt = true;
                    }
                    continue;
                }
                rewrittenExt = *em;
                rewrittenExt.handleTypes = (em->handleTypes & ~OHOS_HANDLE_BITS) |
                                           VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
            } else {
                rewrittenExt = *em;
            }
            rewrittenExt.pNext = nullptr;
            hasRewrittenExt = true;
        } else {
            keepNodes.push_back(cur);
        }
    }

    if (nativeBuf && !hasRewrittenExt && !g_isVenus) {
        rewrittenExt.sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
        rewrittenExt.pNext = nullptr;
        rewrittenExt.handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        hasRewrittenExt = true;
    }

    if (copy.format == VK_FORMAT_UNDEFINED) {
        if (nativeBuf && nativeBuf->handle) {
            auto *h = reinterpret_cast<const OhosBufferHandle *>(nativeBuf->handle);
            copy.format = OhosPixelFormatToVk(h->format);
        } else if (extFmt && extFmt->externalFormat) {
            copy.format = OhosPixelFormatToVk(static_cast<int32_t>(extFmt->externalFormat));
        }
        if (copy.format == VK_FORMAT_UNDEFINED) copy.format = VK_FORMAT_R8G8B8A8_UNORM;
    }

    if (g_isVenus) {
        copy.flags &= ~VK_IMAGE_CREATE_PROTECTED_BIT;
    }

    if (isOhosExternal) {
        if (!g_isVenus) {
            // Linear tiling ensures row layout directly matches dma-buf linear pitch
            copy.tiling = VK_IMAGE_TILING_LINEAR;
        } else {
            // KosmicKrisp creates MTLTextureType2DArray for 2D renderable/sampled images;
            // Metal disallows linear tiling on 2DArray textures. Use OPTIMAL + staging copy.
            copy.tiling = VK_IMAGE_TILING_OPTIMAL;
            copy.usage |= VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        }
    }
    if (g_isVenus && copy.tiling == VK_IMAGE_TILING_LINEAR) {
        constexpr VkImageUsageFlags kMetalArrayUsages =
            VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_STORAGE_BIT |
            VK_IMAGE_USAGE_INPUT_ATTACHMENT_BIT |
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT;
        if (copy.usage & kMetalArrayUsages) {
            copy.tiling = VK_IMAGE_TILING_OPTIMAL;
        }
    }

    if (g_isVenus) {
        static int ciPreLogCnt = 0;
        if (ciPreLogCnt++ < 10) {
            fprintf(stderr,
                    "hmos7-vk: CreateImage pre ext=%d type=%d %ux%ux%u mips=%u layers=%u samp=%u til=%d fmt=%d use=0x%x flags=0x%x\n",
                    int(isOhosExternal), int(copy.imageType),
                    copy.extent.width, copy.extent.height, copy.extent.depth,
                    copy.mipLevels, copy.arrayLayers, unsigned(copy.samples),
                    int(copy.tiling), int(copy.format), copy.usage, copy.flags);
            fflush(stderr);
        }
    }

    // Build clean pNext chain (if there were other non-OHOS structs, only attach rewrittenExt if none conflict)
    // Simple safe chain: rewrittenExt -> (first kept node if only 1, or nullptr if we stripped OHOS nodes).
    if (hasRewrittenExt) {
        rewrittenExt.pNext = keepNodes.empty() ? nullptr : keepNodes[0];
        copy.pNext = &rewrittenExt;
    } else if (nativeBuf || extFmt || isOhosExternal) {
        copy.pNext = keepNodes.empty() ? nullptr : keepNodes[0];
    }

    VkResult res = fnCreate(device, &copy, pAllocator, pImage);
    if (res != VK_SUCCESS) {
        fprintf(stderr, "hmos7-vk-sw: CreateImage FAIL res=%d ext=%d %ux%u fmt=%d til=%d use=0x%x flags=0x%x\n",
                int(res), int(isOhosExternal), copy.extent.width, copy.extent.height,
                int(copy.format), int(copy.tiling), copy.usage, copy.flags);
        VkAppLog("CreateImage FAIL res=%d ext=%d nb=%d %ux%u fmt=%d til=%d use=0x%x flags=0x%x",
                 int(res), int(isOhosExternal), int(nativeBuf != nullptr),
                 copy.extent.width, copy.extent.height, int(copy.format), int(copy.tiling),
                 copy.usage, copy.flags);
        return res;
    }
    if (isOhosExternal) {
        VkAppLog("CreateImage OK ext=1 nb=%d %ux%u fmt=%d til=%d use=0x%x",
                 int(nativeBuf != nullptr), copy.extent.width, copy.extent.height,
                 int(copy.format), int(copy.tiling), copy.usage);
    }
    static int ciLogCnt = 0;
    if (isOhosExternal && ciLogCnt++ < 6) {
        fprintf(stderr, "hmos7-vk-sw: CreateImage OK %ux%u fmt=%d til=%d use=0x%x\n",
                copy.extent.width, copy.extent.height, int(copy.format), int(copy.tiling), copy.usage);
    }

    // For VK_OHOS_native_buffer, immediately import/allocate and bind so swapchain image is ready.
    if (nativeBuf && nativeBuf->handle && fnAlloc && fnBind) {
        auto *h = reinterpret_cast<const OhosBufferHandle *>(nativeBuf->handle);
        if (h->fd < 0 || h->size <= 0) {
            if (fnDestroyImg) fnDestroyImg(device, *pImage, pAllocator);
            *pImage = VK_NULL_HANDLE;
            return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        }
        VkMemoryRequirements reqs{};
        if (fnReqs) fnReqs(device, *pImage, &reqs);
        size_t mapLen = static_cast<size_t>(h->size);
        void *mapped = mmap(nullptr, mapLen, PROT_READ | PROT_WRITE, MAP_SHARED, h->fd, 0);
        if (mapped == MAP_FAILED) {
            fprintf(stderr, "hmos7-vk-sw: CreateImage mmap fd=%d len=%zu errno=%d\n", h->fd, mapLen, errno);
            if (fnDestroyImg) fnDestroyImg(device, *pImage, pAllocator);
            *pImage = VK_NULL_HANDLE;
            return VK_ERROR_MEMORY_MAP_FAILED;
        }

        if (g_isVenus) {
            VkDeviceSize paddedNbSz =
                ((static_cast<VkDeviceSize>(mapLen) + static_cast<VkDeviceSize>(mapLen) / 4 + 0x100000ULL) +
                 0xFFFFULL) & ~0xFFFFULL;
            VkDeviceSize allocSz = std::max(std::max(reqs.size, static_cast<VkDeviceSize>(mapLen)), paddedNbSz);
            uint32_t chosenMemType = hostMemIdx;
            if (reqs.memoryTypeBits != 0 && ((reqs.memoryTypeBits & (1u << hostMemIdx)) == 0)) {
                for (uint32_t b = 0; b < 32; ++b) {
                    if (reqs.memoryTypeBits & (1u << b)) {
                        chosenMemType = b;
                        break;
                    }
                }
            }
            VkMemoryAllocateInfo ai{};
            ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
            ai.allocationSize = allocSz;
            ai.memoryTypeIndex = chosenMemType;
            VkDeviceMemory mem = VK_NULL_HANDLE;
            res = fnAlloc(device, &ai, pAllocator, &mem);
            VkAppLog("CreateImage(nativeBuf) alloc res=%d %ux%u fmt=%d fd=%d mapLen=%zu reqSz=%llu allocSz=%llu memType=%u (bits=0x%x host=%u)",
                     int(res), copy.extent.width, copy.extent.height, int(copy.format),
                     h->fd, mapLen, static_cast<unsigned long long>(reqs.size),
                     static_cast<unsigned long long>(allocSz), chosenMemType,
                     reqs.memoryTypeBits, hostMemIdx);
            if (res != VK_SUCCESS) {
                munmap(mapped, mapLen);
                if (fnDestroyImg) fnDestroyImg(device, *pImage, pAllocator);
                *pImage = VK_NULL_HANDLE;
                return res;
            }
            res = fnBind(device, *pImage, mem, 0);
            if (res != VK_SUCCESS) {
                VkAppLog("CreateImage(nativeBuf) bind FAIL res=%d %ux%u", int(res), copy.extent.width, copy.extent.height);
                std::lock_guard<std::mutex> lk(g_mu);
                auto it = g_devices.find(device);
                if (it != g_devices.end() && it->second.freeMemory)
                    it->second.freeMemory(device, mem, pAllocator);
                munmap(mapped, mapLen);
                if (fnDestroyImg) fnDestroyImg(device, *pImage, pAllocator);
                *pImage = VK_NULL_HANDLE;
                return res;
            }
            uint32_t w = copy.extent.width;
            uint32_t ht = copy.extent.height;
            uint32_t bpp = VkFormatBpp(copy.format);
            VkDeviceSize tightSz = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(ht) *
                                   static_cast<VkDeviceSize>(bpp ? bpp : 4);
            VkDeviceSize stagingSz = std::max(static_cast<VkDeviceSize>(mapLen), tightSz);
            bool isWritable = (copy.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) != 0;
            SyncedBuffer sb{mapped, mapLen, h->stride, h->height, nullptr, 0,
                            static_cast<VkDeviceSize>(w) * (bpp ? bpp : 4), stagingSz, isWritable,
                            *pImage, w, ht, bpp, VK_NULL_HANDLE, VK_NULL_HANDLE, isWritable};
            {
                std::lock_guard<std::mutex> lk(g_mu);
                auto it = g_devices.find(device);
                if (it != g_devices.end()) {
                    it->second.ownedImageMem[*pImage] = mem;
                    if (pAllocator) it->second.ownedImageAllocators[*pImage] = *pAllocator;
                    it->second.imgSynced[*pImage] = sb;
                    it->second.memSynced[mem] = sb;
                }
            }

            CopyNbToImage(device, sb);
            return VK_SUCCESS;
        }

        VkMemoryDedicatedAllocateInfo ded{};
        ded.sType = VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
        ded.image = *pImage;
        VkImportMemoryHostPointerInfoEXT imp{};
        imp.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
        imp.pNext = &ded;
        imp.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        imp.pHostPointer = mapped;
        VkMemoryAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
        ai.pNext = &imp;
        // Host pointer import size must not exceed mapped dma-buf length
        ai.allocationSize = static_cast<VkDeviceSize>(mapLen);
        ai.memoryTypeIndex = hostMemIdx;

        VkDeviceMemory mem = VK_NULL_HANDLE;
        res = fnAlloc(device, &ai, pAllocator, &mem);
        if (res != VK_SUCCESS) {
            munmap(mapped, mapLen);
            if (fnDestroyImg) fnDestroyImg(device, *pImage, pAllocator);
            *pImage = VK_NULL_HANDLE;
            return res;
        }
        res = fnBind(device, *pImage, mem, 0);
        if (res != VK_SUCCESS) {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_devices.find(device);
            if (it != g_devices.end() && it->second.freeMemory)
                it->second.freeMemory(device, mem, pAllocator);
            munmap(mapped, mapLen);
            if (fnDestroyImg) fnDestroyImg(device, *pImage, pAllocator);
            *pImage = VK_NULL_HANDLE;
            return res;
        }
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            it->second.ownedImageMem[*pImage] = mem;
            if (pAllocator) it->second.ownedImageAllocators[*pImage] = *pAllocator;
            it->second.memToMapped[mem] = {mapped, mapLen};
        }
    }

    if (g_isVenus && pImage && *pImage) {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            bool isWritable = (copy.usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) != 0;
            it->second.imgDims[*pImage] = ImgMeta{copy.extent.width, copy.extent.height, VkFormatBpp(copy.format), isWritable};
        }
    }

    return VK_SUCCESS;
}

static std::atomic<uint32_t> g_allocNbCnt{0};
static std::atomic<uint32_t> g_freeMemCnt{0};
static std::atomic<uint32_t> g_destroyImgCnt{0};
static std::atomic<uint32_t> g_freshAllocCnt{0};
static std::atomic<uint32_t> g_reuseCnt{0};

VKAPI_ATTR void VKAPI_CALL wrap_DestroyImage(
    VkDevice device, VkImage image, const VkAllocationCallbacks *pAllocator) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    PFN_vkDestroyImage fnDestroy = nullptr;
    PFN_vkFreeMemory fnFree = nullptr;
    PFN_vkUnmapMemory fnUnmap = nullptr;
    PFN_vkDestroyBuffer fnDestroyBuf = nullptr;
    VkDeviceMemory ownedMem = VK_NULL_HANDLE;
    VkDeviceMemory freePoolMem = VK_NULL_HANDLE;
    std::pair<void *, size_t> freePoolMapped{nullptr, 0};
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    std::pair<void *, size_t> mapped{nullptr, 0};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            fnDestroy = it->second.destroyImage;
            fnFree = it->second.freeMemory;
            fnUnmap = it->second.unmapMemory;
            fnDestroyBuf = it->second.destroyBuffer;
            if (it->second.imgSynced.erase(image) > 0) g_destroyImgCnt.fetch_add(1);
            it->second.imgDims.erase(image);
            for (auto &kv : it->second.memSynced) {
                if (kv.second.image == image) kv.second.image = VK_NULL_HANDLE;
            }
            auto ipit = it->second.imgToPoolMem.find(image);
            if (ipit != it->second.imgToPoolMem.end()) {
                VkDeviceMemory pm = ipit->second;
                it->second.imgToPoolMem.erase(ipit);
                auto pmit = it->second.poolMemToIno.find(pm);
                if (pmit != it->second.poolMemToIno.end()) {
                    auto pit = it->second.inoToPool.find(pmit->second);
                    if (pit != it->second.inoToPool.end() && pit->second.mem == pm) {
                        if (pit->second.boundImages > 0) pit->second.boundImages--;
                        if (pit->second.boundImages == 0 && pit->second.freeRequested) {
                            freePoolMem = pit->second.mem;
                            freePoolMapped = {pit->second.nbPtr, pit->second.nbSize};
                            it->second.inoToPool.erase(pit);
                            it->second.poolMemToIno.erase(pmit);
                            it->second.pooledMems.erase(pm);
                            auto sit = it->second.memSynced.find(pm);
                            if (sit != it->second.memSynced.end()) {
                                for (auto img = it->second.imgSynced.begin(); img != it->second.imgSynced.end(); ) {
                                    if (img->second.nbPtr == sit->second.nbPtr) img = it->second.imgSynced.erase(img);
                                    else ++img;
                                }
                                it->second.memSynced.erase(sit);
                            }
                        }
                    }
                }
            }
            auto mit = it->second.ownedImageMem.find(image);
            if (mit != it->second.ownedImageMem.end()) {
                ownedMem = mit->second;
                it->second.ownedImageMem.erase(mit);
                it->second.ownedImageAllocators.erase(image);
                auto sit = it->second.memSynced.find(ownedMem);
                if (sit != it->second.memSynced.end()) {
                    mapped = {sit->second.nbPtr, sit->second.nbSize};
                    stagingBuf = sit->second.stagingBuf;
                    stagingMem = sit->second.stagingMem;
                    it->second.memSynced.erase(sit);
                } else {
                    auto mapIt = it->second.memToMapped.find(ownedMem);
                    if (mapIt != it->second.memToMapped.end()) {
                        mapped = mapIt->second;
                        it->second.memToMapped.erase(mapIt);
                    }
                }
            }
        }
    }
    if (fnDestroy) fnDestroy(device, image, pAllocator);
    if (stagingMem != VK_NULL_HANDLE) {
        if (fnUnmap) fnUnmap(device, stagingMem);
        if (fnFree) fnFree(device, stagingMem, pAllocator);
    }
    if (stagingBuf != VK_NULL_HANDLE && fnDestroyBuf) {
        fnDestroyBuf(device, stagingBuf, pAllocator);
    }
    if (ownedMem != VK_NULL_HANDLE) {
        if (fnFree) fnFree(device, ownedMem, pAllocator);
    }
    if (mapped.first && mapped.first != MAP_FAILED) munmap(mapped.first, mapped.second);
    if (freePoolMem != VK_NULL_HANDLE) {
        if (fnFree) fnFree(device, freePoolMem, nullptr);
    }
    if (freePoolMapped.first && freePoolMapped.first != MAP_FAILED) {
        munmap(freePoolMapped.first, freePoolMapped.second);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_AllocateMemory(
    VkDevice device,
    const VkMemoryAllocateInfo *pAllocateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkDeviceMemory *pMemory) {
    PFN_vkAllocateMemory fnAlloc = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end() || !it->second.allocateMemory) return VK_ERROR_INITIALIZATION_FAILED;
        fnAlloc = it->second.allocateMemory;
    }

    const VkImportNativeBufferInfoOHOS *impNb = nullptr;
    const VkMemoryDedicatedAllocateInfo *dedIn = nullptr;
    const VkExportMemoryAllocateInfo *expIn = nullptr;
    for (auto *cur = static_cast<const VkBaseInStructure *>(pAllocateInfo->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_IMPORT_NATIVE_BUFFER_INFO_OHOS) {
            impNb = reinterpret_cast<const VkImportNativeBufferInfoOHOS *>(cur);
        } else if (cur->sType == VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO) {
            dedIn = reinterpret_cast<const VkMemoryDedicatedAllocateInfo *>(cur);
        } else if (cur->sType == VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO) {
            expIn = reinterpret_cast<const VkExportMemoryAllocateInfo *>(cur);
        }
    }

    if (!impNb && !(expIn && (expIn->handleTypes & OHOS_HANDLE_BITS))) {
        return fnAlloc(device, pAllocateInfo, pAllocator, pMemory);
    }

    VkMemoryAllocateInfo copy = *pAllocateInfo;
    VkMemoryDedicatedAllocateInfo dedCopy{};
    if (dedIn) {
        dedCopy = *dedIn;
        dedCopy.pNext = nullptr;
    }

    if (impNb) {
        const auto &nb = GetNativeBufferApi();
        if (!impNb->buffer || !nb.getHandle) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        const OhosBufferHandle *h = nb.getHandle(impNb->buffer);
        if (!h || h->fd < 0 || h->size <= 0) return VK_ERROR_INVALID_EXTERNAL_HANDLE;
        size_t mapLen = static_cast<size_t>(h->size);
        if (g_isVenus) {
            uint64_t inoKey = 0;
            struct stat st{};
            if (fstat(h->fd, &st) == 0 && st.st_ino != 0) {
                inoKey = (static_cast<uint64_t>(st.st_dev) << 32) ^ static_cast<uint64_t>(st.st_ino);
            }
            PFN_vkGetImageMemoryRequirements fnImgReqs = nullptr;
            uint32_t hostMemIdx = copy.memoryTypeIndex;
            uint32_t w = h->width > 0 ? static_cast<uint32_t>(h->width) : 0;
            uint32_t ht = h->height > 0 ? static_cast<uint32_t>(h->height) : 0;
            uint32_t bpp = VkFormatBpp(OhosPixelFormatToVk(h->format));
            bool isWritable = true;
            {
                std::lock_guard<std::mutex> lk(g_mu);
                auto it = g_devices.find(device);
                if (it != g_devices.end()) {
                    fnImgReqs = it->second.getImageMemReqs;
                    hostMemIdx = it->second.hostVisibleMemType;
                    if (dedIn && dedIn->image != VK_NULL_HANDLE) {
                        auto dit = it->second.imgDims.find(dedIn->image);
                        if (dit != it->second.imgDims.end()) {
                            w = dit->second.width;
                            ht = dit->second.height;
                            bpp = dit->second.bpp;
                            isWritable = dit->second.writable;
                        }
                    }
                }
            }
            VkMemoryRequirements imgReqs{};
            if (dedIn && dedIn->image != VK_NULL_HANDLE && fnImgReqs) {
                fnImgReqs(device, dedIn->image, &imgReqs);
            }
            VkDeviceSize paddedNbSz =
                ((static_cast<VkDeviceSize>(mapLen) + static_cast<VkDeviceSize>(mapLen) / 4 + 0x100000ULL) +
                 0xFFFFULL) & ~0xFFFFULL;
            VkDeviceSize neededAllocSz = std::max(std::max(copy.allocationSize, paddedNbSz), imgReqs.size);
            VkDeviceSize tightSz = static_cast<VkDeviceSize>(w) * static_cast<VkDeviceSize>(ht) *
                                   static_cast<VkDeviceSize>(bpp ? bpp : 4);
            VkDeviceSize stagingSz = std::max(static_cast<VkDeviceSize>(mapLen), tightSz);
            VkImage boundImg = (dedIn && dedIn->image != VK_NULL_HANDLE) ? dedIn->image : VK_NULL_HANDLE;

            // Reuse one non-dedicated VkDeviceMemory + mmap per (device, st_ino).
            if (inoKey != 0 && pMemory) {
                std::lock_guard<std::mutex> lk(g_mu);
                auto it = g_devices.find(device);
                if (it != g_devices.end()) {
                    auto pit = it->second.inoToPool.find(inoKey);
                    if (pit != it->second.inoToPool.end()) {
                        auto &pool = pit->second;
                        if (pool.mem != VK_NULL_HANDLE &&
                            pool.allocSize >= neededAllocSz &&
                            pool.nbPtr && pool.nbPtr != MAP_FAILED &&
                            pool.nbSize >= mapLen) {
                            pool.freeRequested = false;
                            SyncedBuffer sb{pool.nbPtr, pool.nbSize, h->stride, h->height, nullptr, 0,
                                            static_cast<VkDeviceSize>(w) * (bpp ? bpp : 4), stagingSz, isWritable,
                                            boundImg, w, ht, bpp, VK_NULL_HANDLE, VK_NULL_HANDLE};
                            it->second.memSynced[pool.mem] = sb;
                            *pMemory = pool.mem;
                            uint32_t ac = g_allocNbCnt.fetch_add(1) + 1;
                            uint32_t rc = g_reuseCnt.fetch_add(1) + 1;
                            if (ac <= 5 || (ac % 25) == 0) {
                                fprintf(stderr, "hmos7-vk-leak: allocNB=%u freshAlloc=%u reuse=%u freeMem=%u destroyImg=%u memSynced=%zu imgSynced=%zu pool=%zu\n",
                                        ac, g_freshAllocCnt.load(), rc, g_freeMemCnt.load(), g_destroyImgCnt.load(),
                                        it->second.memSynced.size(), it->second.imgSynced.size(), it->second.pooledMems.size());
                                fflush(stderr);
                            }
                            return VK_SUCCESS;
                        }
                    }
                }
            }

            void *mapped = mmap(nullptr, mapLen, PROT_READ | PROT_WRITE, MAP_SHARED, h->fd, 0);
            if (mapped == MAP_FAILED) {
                fprintf(stderr, "hmos7-vk-sw: AllocNB mmap fd=%d len=%zu errno=%d\n", h->fd, mapLen, errno);
                return VK_ERROR_MEMORY_MAP_FAILED;
            }
            // Non-dedicated allocation so multiple VkImage aliases can safely bind at offset 0.
            copy.pNext = nullptr;
            copy.allocationSize = neededAllocSz;
            copy.memoryTypeIndex = hostMemIdx;
            VkResult res = fnAlloc(device, &copy, pAllocator, pMemory);
            static int venusAllocLogCnt = 0;
            if (res != VK_SUCCESS || venusAllocLogCnt++ < 3) {
                fprintf(stderr, "hmos7-vk: Venus AllocNB res=%d fd=%d sz=%llu imgReq=%llu %ux%u bpp=%u ino=%llu\n",
                        int(res), h->fd, static_cast<unsigned long long>(copy.allocationSize),
                        static_cast<unsigned long long>(imgReqs.size), w, ht, bpp,
                        static_cast<unsigned long long>(inoKey));
            }
            if (res != VK_SUCCESS) {
                munmap(mapped, mapLen);
                return res;
            }
            SyncedBuffer sb{mapped, mapLen, h->stride, h->height, nullptr, 0,
                            static_cast<VkDeviceSize>(w) * (bpp ? bpp : 4), stagingSz, isWritable,
                            boundImg, w, ht, bpp, VK_NULL_HANDLE, VK_NULL_HANDLE};
            if (pMemory && *pMemory) {
                std::lock_guard<std::mutex> lk(g_mu);
                auto it = g_devices.find(device);
                if (it != g_devices.end()) {
                    it->second.memSynced[*pMemory] = sb;
                    if (inoKey != 0) {
                        it->second.inoToPool[inoKey] = DeviceInfo::PooledNbMem{
                            *pMemory, neededAllocSz, mapped, mapLen, inoKey, 0, false};
                        it->second.poolMemToIno[*pMemory] = inoKey;
                        it->second.pooledMems.insert(*pMemory);
                    }
                    uint32_t ac = g_allocNbCnt.fetch_add(1) + 1;
                    uint32_t fc = g_freshAllocCnt.fetch_add(1) + 1;
                    if (ac <= 5 || (ac % 25) == 0) {
                        fprintf(stderr, "hmos7-vk-leak: allocNB=%u freshAlloc=%u reuse=%u freeMem=%u destroyImg=%u memSynced=%zu imgSynced=%zu pool=%zu\n",
                                ac, fc, g_reuseCnt.load(), g_freeMemCnt.load(), g_destroyImgCnt.load(),
                                it->second.memSynced.size(), it->second.imgSynced.size(), it->second.pooledMems.size());
                        fflush(stderr);
                    }
                }
            }
            return VK_SUCCESS;
        }

        void *mapped = mmap(nullptr, mapLen, PROT_READ | PROT_WRITE, MAP_SHARED, h->fd, 0);
        if (mapped == MAP_FAILED) {
            fprintf(stderr, "hmos7-vk-sw: AllocNB mmap fd=%d len=%zu errno=%d\n", h->fd, mapLen, errno);
            return VK_ERROR_MEMORY_MAP_FAILED;
        }

        VkImportMemoryHostPointerInfoEXT impHost{};
        impHost.sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT;
        impHost.pNext = dedIn ? &dedCopy : nullptr;
        impHost.handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT;
        impHost.pHostPointer = mapped;

        copy.pNext = &impHost;
        copy.allocationSize = static_cast<VkDeviceSize>(mapLen);
        VkResult res = fnAlloc(device, &copy, pAllocator, pMemory);
        static int allocLogCnt = 0;
        if (res != VK_SUCCESS || allocLogCnt++ < 6) {
            fprintf(stderr, "hmos7-vk-sw: AllocNB(hostptr) res=%d fd=%d ptr=%p sz=%llu memType=%u dedImg=%p\n",
                    int(res), h->fd, mapped, (unsigned long long)copy.allocationSize,
                    copy.memoryTypeIndex, (void*)(dedIn ? dedIn->image : VK_NULL_HANDLE));
        }
        if (res != VK_SUCCESS) {
            munmap(mapped, mapLen);
            return res;
        }
        if (pMemory && *pMemory) {
            if (nb.ref) nb.ref(impNb->buffer);
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_devices.find(device);
            if (it != g_devices.end()) {
                it->second.memToNativeBuf[*pMemory] = impNb->buffer;
                it->second.memToMapped[*pMemory] = {mapped, mapLen};
            }
        }
        return VK_SUCCESS;
    }

    // Export OHOS handle type -> rewrite to OPAQUE_FD_BIT
    VkExportMemoryAllocateInfo expCopy = *expIn;
    expCopy.handleTypes = (expIn->handleTypes & ~OHOS_HANDLE_BITS) |
                          VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    expCopy.pNext = dedIn ? &dedCopy : nullptr;
    copy.pNext = &expCopy;
    return fnAlloc(device, &copy, pAllocator, pMemory);
}

VKAPI_ATTR void VKAPI_CALL wrap_FreeMemory(
    VkDevice device, VkDeviceMemory memory, const VkAllocationCallbacks *pAllocator) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    PFN_vkFreeMemory fnFree = nullptr;
    PFN_vkUnmapMemory fnUnmap = nullptr;
    PFN_vkDestroyBuffer fnDestroyBuf = nullptr;
    struct OH_NativeBuffer *buf = nullptr;
    bool wasSynced = false;
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    VkDeviceMemory stagingMem = VK_NULL_HANDLE;
    std::pair<void *, size_t> mapped{nullptr, 0};
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            if (it->second.pooledMems.count(memory) > 0) {
                g_freeMemCnt.fetch_add(1);
                auto pmit = it->second.poolMemToIno.find(memory);
                if (pmit != it->second.poolMemToIno.end()) {
                    auto pit = it->second.inoToPool.find(pmit->second);
                    if (pit != it->second.inoToPool.end() && pit->second.mem == memory) {
                        pit->second.freeRequested = true;
                        if (pit->second.boundImages > 0) {
                            return;
                        }
                        it->second.inoToPool.erase(pit);
                        it->second.poolMemToIno.erase(pmit);
                        it->second.pooledMems.erase(memory);
                    } else {
                        return;
                    }
                } else {
                    return;
                }
            }
            fnFree = it->second.freeMemory;
            fnUnmap = it->second.unmapMemory;
            fnDestroyBuf = it->second.destroyBuffer;
            for (auto owned = it->second.ownedImageMem.begin(); owned != it->second.ownedImageMem.end(); ) {
                if (owned->second == memory) {
                    it->second.ownedImageAllocators.erase(owned->first);
                    owned = it->second.ownedImageMem.erase(owned);
                } else {
                    ++owned;
                }
            }
            auto mit = it->second.memToNativeBuf.find(memory);
            if (mit != it->second.memToNativeBuf.end()) {
                buf = mit->second;
                it->second.memToNativeBuf.erase(mit);
            }
            auto sit = it->second.memSynced.find(memory);
            if (sit != it->second.memSynced.end()) {
                wasSynced = true;
                g_freeMemCnt.fetch_add(1);
                for (auto img = it->second.imgSynced.begin(); img != it->second.imgSynced.end(); ) {
                    if (img->second.nbPtr == sit->second.nbPtr) img = it->second.imgSynced.erase(img);
                    else ++img;
                }
                mapped = {sit->second.nbPtr, sit->second.nbSize};
                stagingBuf = sit->second.stagingBuf;
                stagingMem = sit->second.stagingMem;
                it->second.memSynced.erase(sit);
            } else {
                auto mapIt = it->second.memToMapped.find(memory);
                if (mapIt != it->second.memToMapped.end()) {
                    mapped = mapIt->second;
                    it->second.memToMapped.erase(mapIt);
                }
            }
        }
    }
    if (g_isVenus) {
        if (stagingMem != VK_NULL_HANDLE) {
            if (fnUnmap) fnUnmap(device, stagingMem);
            if (fnFree) fnFree(device, stagingMem, pAllocator);
        }
        if (stagingBuf != VK_NULL_HANDLE && fnDestroyBuf) {
            fnDestroyBuf(device, stagingBuf, pAllocator);
        }
    } else if (wasSynced && fnUnmap) {
        fnUnmap(device, memory);
    }
    if (fnFree) fnFree(device, memory, pAllocator);
    if (mapped.first && mapped.first != MAP_FAILED) munmap(mapped.first, mapped.second);
    if (buf) {
        const auto &nb = GetNativeBufferApi();
        if (nb.unref) nb.unref(buf);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateImageView(
    VkDevice device,
    const VkImageViewCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkImageView *pView) {
    PFN_vkCreateImageView fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end() || !it->second.createImageView) return VK_ERROR_INITIALIZATION_FAILED;
        fn = it->second.createImageView;
    }
    bool hasExtFmt = false;
    uint64_t extVal = 0;
    const void *cleanNext = nullptr;
    for (auto *cur = static_cast<const VkBaseInStructure *>(pCreateInfo->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_OHOS) {
            hasExtFmt = true;
            extVal = reinterpret_cast<const VkExternalFormatOHOS *>(cur)->externalFormat;
        } else if (!cleanNext) {
            cleanNext = cur;
        }
    }
    if (!hasExtFmt) return fn(device, pCreateInfo, pAllocator, pView);
    VkImageViewCreateInfo copy = *pCreateInfo;
    copy.pNext = cleanNext;
    if (copy.format == VK_FORMAT_UNDEFINED && extVal) {
        copy.format = OhosPixelFormatToVk(static_cast<int32_t>(extVal));
        if (copy.format == VK_FORMAT_UNDEFINED) copy.format = VK_FORMAT_R8G8B8A8_UNORM;
    }
    return fn(device, &copy, pAllocator, pView);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateSamplerYcbcrConversion(
    VkDevice device,
    const VkSamplerYcbcrConversionCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSamplerYcbcrConversion *pYcbcrConversion) {
    PFN_vkCreateSamplerYcbcrConversion fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end() || !it->second.createYcbcr) return VK_ERROR_INITIALIZATION_FAILED;
        fn = it->second.createYcbcr;
    }
    bool hasExtFmt = false;
    uint64_t extVal = 0;
    for (auto *cur = static_cast<const VkBaseInStructure *>(pCreateInfo->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_OHOS) {
            hasExtFmt = true;
            extVal = reinterpret_cast<const VkExternalFormatOHOS *>(cur)->externalFormat;
        }
    }
    if (!hasExtFmt) return fn(device, pCreateInfo, pAllocator, pYcbcrConversion);
    VkSamplerYcbcrConversionCreateInfo copy = *pCreateInfo;
    copy.pNext = nullptr;
    if (copy.format == VK_FORMAT_UNDEFINED && extVal) {
        copy.format = OhosPixelFormatToVk(static_cast<int32_t>(extVal));
        if (copy.format == VK_FORMAT_UNDEFINED) copy.format = VK_FORMAT_G8_B8R8_2PLANE_420_UNORM;
    }
    return fn(device, &copy, pAllocator, pYcbcrConversion);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_GetSwapchainGrallocUsageOHOS(
    VkDevice /*device*/, VkFormat /*format*/, VkImageUsageFlags /*imageUsage*/, uint64_t *grallocUsage) {
    if (!grallocUsage) return VK_ERROR_INITIALIZATION_FAILED;
    // CPU_READ | CPU_WRITE | HW_RENDER | HW_TEXTURE (linear dma_heap/system compatible)
    *grallocUsage = 0x3ULL | (1ULL << 4) | (1ULL << 6);
    VkAppLog("GetSwapchainGrallocUsageOHOS -> 0x%llx", static_cast<unsigned long long>(*grallocUsage));
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_AcquireImageOHOS(
    VkDevice device,
    VkImage image,
    int32_t nativeFenceFd,
    VkSemaphore semaphore,
    VkFence fence) {
    if (nativeFenceFd >= 0) {
        pollfd p{nativeFenceFd, POLLIN, 0};
        int rc;
        do { rc = poll(&p, 1, 1000); } while (rc < 0 && errno == EINTR);
        close(nativeFenceFd);
    }
    static std::atomic<uint32_t> acqLog{0};
    if (acqLog.fetch_add(1) < 10) {
        VkAppLog("AcquireImageOHOS img=%p fd=%d sem=%p fence=%p",
                 (void *)image, nativeFenceFd, (void *)semaphore, (void *)fence);
    }
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();

    VkQueue q = VK_NULL_HANDLE;
    PFN_vkQueueSubmit fnSubmit = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) {
            q = it->second.cachedQueue;
            fnSubmit = it->second.queueSubmit;
            if (g_isVenus) {
                auto sit = it->second.imgSynced.find(image);
                if (sit != it->second.imgSynced.end() && sit->second.writable)
                    sit->second.dirty = true;
            }
        }
    }
    if (semaphore == VK_NULL_HANDLE && fence == VK_NULL_HANDLE) return VK_SUCCESS;
    if (!q || !fnSubmit) return VK_SUCCESS;
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    if (semaphore != VK_NULL_HANDLE) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &semaphore;
    }
    VkResult res = fnSubmit(q, 1, &si, fence);
    static std::atomic<uint32_t> acqExitLog{0};
    if (acqExitLog.fetch_add(1) < 10) {
        VkAppLog("AcquireImageOHOS exit res=%d q=%p", int(res), (void *)q);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_SetNativeFenceFdOpenHarmony(
    VkDevice device, int32_t nativeFenceFd, VkSemaphore semaphore, VkFence fence) {
    return wrap_AcquireImageOHOS(device, VK_NULL_HANDLE, nativeFenceFd, semaphore, fence);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_QueueSignalReleaseImageOHOS(
    VkQueue queue,
    uint32_t waitSemaphoreCount,
    const VkSemaphore *pWaitSemaphores,
    VkImage image,
    int32_t *pNativeFenceFd) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    static std::atomic<uint32_t> relLog{0};
    if (relLog.fetch_add(1) < 10) {
        VkAppLog("QueueSignalReleaseImageOHOS q=%p waitCnt=%u img=%p",
                 (void *)queue, waitSemaphoreCount, (void *)image);
    }
    PFN_vkQueueSubmit fnSubmit = nullptr;
    PFN_vkQueueWaitIdle fnWait = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    SyncedBuffer sb{};
    bool hasSync = false;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto qit = g_queueToDev.find(queue);
        if (qit != g_queueToDev.end()) {
            dev = qit->second;
            auto dit = g_devices.find(qit->second);
            if (dit != g_devices.end()) {
                fnSubmit = dit->second.queueSubmit;
                fnWait = dit->second.queueWaitIdle;
                if (g_isVenus && image != VK_NULL_HANDLE) {
                    auto sit = dit->second.imgSynced.find(image);
                    if (sit != dit->second.imgSynced.end()) {
                        sb = sit->second;
                        hasSync = true;
                        sit->second.dirty = false;
                    }
                }
            }
        }
    }
    if (g_isVenus) {
        std::lock_guard<std::recursive_mutex> clk(g_copyMu);
        if (waitSemaphoreCount > 0 && pWaitSemaphores && fnSubmit) {
            std::vector<VkPipelineStageFlags> stages(waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.waitSemaphoreCount = waitSemaphoreCount;
            si.pWaitSemaphores = pWaitSemaphores;
            si.pWaitDstStageMask = stages.data();
            fnSubmit(queue, 1, &si, VK_NULL_HANDLE);
        }
        if (fnWait) fnWait(queue);
    } else {
        if (waitSemaphoreCount > 0 && pWaitSemaphores && fnSubmit) {
            std::vector<VkPipelineStageFlags> stages(waitSemaphoreCount, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT);
            VkSubmitInfo si{};
            si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
            si.waitSemaphoreCount = waitSemaphoreCount;
            si.pWaitSemaphores = pWaitSemaphores;
            si.pWaitDstStageMask = stages.data();
            fnSubmit(queue, 1, &si, VK_NULL_HANDLE);
        }
        if (fnWait) fnWait(queue);
    }
    if (hasSync) {
        if (g_isVenus) {
            if (!CopyImageToNb(dev, sb)) {
                std::lock_guard<std::mutex> lk(g_mu);
                g_devices.at(dev).imgSynced.at(image).dirty = true;
            }
        } else CopyVkToNb(sb);
    }
    if (pNativeFenceFd) *pNativeFenceFd = -1;
    return VK_SUCCESS;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateSemaphore(
    VkDevice device,
    const VkSemaphoreCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkSemaphore *pSemaphore) {
    PFN_vkCreateSemaphore fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.createSemaphore;
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    bool hasSyncFd = false;
    for (auto *cur = static_cast<const VkBaseInStructure *>(pCreateInfo->pNext); cur; cur = cur->pNext) {
        if (cur->sType == VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO) {
            auto *es = reinterpret_cast<const VkExportSemaphoreCreateInfo *>(cur);
            if (es->handleTypes & VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) hasSyncFd = true;
        }
    }
    if (!hasSyncFd) return fn(device, pCreateInfo, pAllocator, pSemaphore);
    VkSemaphoreCreateInfo copy = *pCreateInfo;
    copy.pNext = nullptr;
    return fn(device, &copy, pAllocator, pSemaphore);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_GetSemaphoreFdKHR(
    VkDevice device, const VkSemaphoreGetFdInfoKHR *pGetFdInfo, int *pFd) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    if (!pGetFdInfo || !pFd) return VK_ERROR_INITIALIZATION_FAILED;
    if (pGetFdInfo->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) {
        static std::atomic<uint32_t> getSemLog{0};
        if (getSemLog.fetch_add(1) < 10) {
            VkAppLog("GetSemaphoreFdKHR SYNC_FD sem=%p", (void *)pGetFdInfo->semaphore);
        }
        PFN_vkDeviceWaitIdle fnWait = nullptr;
        std::vector<SyncedBuffer> toSync;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_devices.find(device);
            if (it != g_devices.end()) {
                fnWait = it->second.deviceWaitIdle;
                if (g_isVenus) {
                    for (auto &kv : it->second.imgSynced) {
                        if (kv.second.writable && kv.second.dirty) {
                            toSync.push_back(kv.second);
                            kv.second.dirty = false;
                        }
                    }
                }
            }
        }
        if (g_isVenus) {
            if (fnWait) {
                std::lock_guard<std::recursive_mutex> clk(g_copyMu);
                fnWait(device);
            }
        } else if (fnWait) {
            fnWait(device);
        }
        for (const auto &sb : toSync) {
            if (g_isVenus) {
                if (!CopyImageToNb(device, sb)) {
                    std::lock_guard<std::mutex> lk(g_mu);
                    g_devices.at(device).imgSynced.at(sb.image).dirty = true;
                }
            } else CopyVkToNb(sb);
        }
        *pFd = -1;
        return VK_SUCCESS;
    }
    PFN_vkGetSemaphoreFdKHR fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.getSemaphoreFd;
    }
    return fn ? fn(device, pGetFdInfo, pFd) : VK_ERROR_FEATURE_NOT_PRESENT;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_ImportSemaphoreFdKHR(
    VkDevice device, const VkImportSemaphoreFdInfoKHR *pImportSemaphoreFdInfo) {
    if (!pImportSemaphoreFdInfo) return VK_ERROR_INITIALIZATION_FAILED;
    if (pImportSemaphoreFdInfo->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) {
        static std::atomic<uint32_t> impSemLog{0};
        if (impSemLog.fetch_add(1) < 10) {
            VkAppLog("ImportSemaphoreFdKHR SYNC_FD sem=%p fd=%d",
                     (void *)pImportSemaphoreFdInfo->semaphore, pImportSemaphoreFdInfo->fd);
        }
        return wrap_AcquireImageOHOS(device, VK_NULL_HANDLE, pImportSemaphoreFdInfo->fd,
                                     pImportSemaphoreFdInfo->semaphore, VK_NULL_HANDLE);
    }
    PFN_vkImportSemaphoreFdKHR fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.importSemaphoreFd;
    }
    return fn ? fn(device, pImportSemaphoreFdInfo) : VK_ERROR_FEATURE_NOT_PRESENT;
}

bool CreateStagingBuffer(VkDevice device, uint32_t hostMemIdx, VkDeviceSize size,
                         VkBuffer &outBuf, VkDeviceMemory &outMem, void *&outPtr) {
    outBuf = VK_NULL_HANDLE;
    outMem = VK_NULL_HANDLE;
    outPtr = nullptr;
    if (size == 0) return false;
    PFN_vkCreateBuffer fnCreateBuf = nullptr;
    PFN_vkGetBufferMemoryRequirements fnReqs = nullptr;
    PFN_vkAllocateMemory fnAlloc = nullptr;
    PFN_vkBindBufferMemory fnBind = nullptr;
    PFN_vkMapMemory fnMap = nullptr;
    PFN_vkDestroyBuffer fnDestroyBuf = nullptr;
    PFN_vkFreeMemory fnFree = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end()) return false;
        fnCreateBuf = it->second.createBuffer;
        fnReqs = it->second.getBufferMemReqs;
        fnAlloc = it->second.allocateMemory;
        fnBind = it->second.bindBufferMemory;
        fnMap = it->second.mapMemory;
        fnDestroyBuf = it->second.destroyBuffer;
        fnFree = it->second.freeMemory;
    }
    if (!fnCreateBuf || !fnReqs || !fnAlloc || !fnBind || !fnMap) return false;
    VkBufferCreateInfo bci{};
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = size;
    bci.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (fnCreateBuf(device, &bci, nullptr, &outBuf) != VK_SUCCESS) {
        fprintf(stderr, "hmos7-vk: CreateStagingBuffer vkCreateBuffer FAIL sz=%llu\n",
                static_cast<unsigned long long>(size));
        return false;
    }
    VkMemoryRequirements reqs{};
    fnReqs(device, outBuf, &reqs);
    VkMemoryAllocateInfo ai{};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = std::max(reqs.size, size);
    ai.memoryTypeIndex = hostMemIdx;
    if (fnAlloc(device, &ai, nullptr, &outMem) != VK_SUCCESS) {
        fprintf(stderr, "hmos7-vk: CreateStagingBuffer vkAllocateMemory FAIL sz=%llu\n",
                static_cast<unsigned long long>(ai.allocationSize));
        if (fnDestroyBuf) fnDestroyBuf(device, outBuf, nullptr);
        outBuf = VK_NULL_HANDLE;
        return false;
    }
    if (fnBind(device, outBuf, outMem, 0) != VK_SUCCESS ||
        fnMap(device, outMem, 0, VK_WHOLE_SIZE, 0, &outPtr) != VK_SUCCESS) {
        fprintf(stderr, "hmos7-vk: CreateStagingBuffer bind/map FAIL sz=%llu\n",
                static_cast<unsigned long long>(ai.allocationSize));
        if (fnDestroyBuf) fnDestroyBuf(device, outBuf, nullptr);
        if (fnFree) fnFree(device, outMem, nullptr);
        outMem = VK_NULL_HANDLE;
        outBuf = VK_NULL_HANDLE;
        outPtr = nullptr;
        return false;
    }
    return true;
}

bool EnsureSharedStaging(VkDevice device, VkDeviceSize needed,
                         VkBuffer &outBuf, void *&outPtr, VkDeviceSize &outSize) {
    outBuf = VK_NULL_HANDLE;
    outPtr = nullptr;
    outSize = 0;
    VkBuffer oldBuf = VK_NULL_HANDLE;
    VkDeviceMemory oldMem = VK_NULL_HANDLE;
    uint32_t hostMemIdx = 0;
    PFN_vkUnmapMemory fnUnmap = nullptr;
    PFN_vkFreeMemory fnFree = nullptr;
    PFN_vkDestroyBuffer fnDestroyBuf = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end()) return false;
        if (it->second.sharedStagingBuf != VK_NULL_HANDLE &&
            it->second.sharedStagingPtr != nullptr &&
            it->second.sharedStagingSize >= needed) {
            outBuf = it->second.sharedStagingBuf;
            outPtr = it->second.sharedStagingPtr;
            outSize = it->second.sharedStagingSize;
            return true;
        }
        oldBuf = it->second.sharedStagingBuf;
        oldMem = it->second.sharedStagingMem;
        it->second.sharedStagingBuf = VK_NULL_HANDLE;
        it->second.sharedStagingMem = VK_NULL_HANDLE;
        it->second.sharedStagingPtr = nullptr;
        it->second.sharedStagingSize = 0;
        hostMemIdx = it->second.hostVisibleMemType;
        fnUnmap = it->second.unmapMemory;
        fnFree = it->second.freeMemory;
        fnDestroyBuf = it->second.destroyBuffer;
    }
    if (oldMem && fnUnmap) fnUnmap(device, oldMem);
    if (oldBuf && fnDestroyBuf) fnDestroyBuf(device, oldBuf, nullptr);
    if (oldMem && fnFree) fnFree(device, oldMem, nullptr);
    VkDeviceSize allocSz = std::max(needed, static_cast<VkDeviceSize>(16ULL * 1024ULL * 1024ULL));
    VkBuffer newBuf = VK_NULL_HANDLE;
    VkDeviceMemory newMem = VK_NULL_HANDLE;
    void *newPtr = nullptr;
    if (!CreateStagingBuffer(device, hostMemIdx, allocSz, newBuf, newMem, newPtr)) {
        return false;
    }
    std::lock_guard<std::mutex> lk(g_mu);
    auto it = g_devices.find(device);
    if (it == g_devices.end()) return false;
    it->second.sharedStagingBuf = newBuf;
    it->second.sharedStagingMem = newMem;
    it->second.sharedStagingPtr = newPtr;
    it->second.sharedStagingSize = allocSz;
    outBuf = newBuf;
    outPtr = newPtr;
    outSize = allocSz;
    return true;
}

void CopyNbToImage(VkDevice device, const SyncedBuffer &sb) {
    if (!sb.nbPtr || sb.nbSize == 0 ||
        sb.image == VK_NULL_HANDLE ||
        sb.width == 0 || sb.height == 0 || sb.bpp == 0) {
        return;
    }
    size_t tightPitch = static_cast<size_t>(sb.width) * static_cast<size_t>(sb.bpp);
    size_t needed = tightPitch * static_cast<size_t>(sb.height);
    size_t rowBytes = (sb.nbStride > 0) ? std::min<size_t>(static_cast<size_t>(sb.nbStride), tightPitch) : tightPitch;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkQueue q = VK_NULL_HANDLE;
    PFN_vkResetCommandBuffer fnReset = nullptr;
    PFN_vkBeginCommandBuffer fnBegin = nullptr;
    PFN_vkEndCommandBuffer fnEnd = nullptr;
    PFN_vkCmdPipelineBarrier fnBarrier = nullptr;
    PFN_vkCmdCopyBufferToImage fnCopy = nullptr;
    PFN_vkQueueSubmit fnSubmit = nullptr;
    PFN_vkQueueWaitIdle fnWait = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end()) return;
        cmd = it->second.copyCmd;
        q = it->second.cachedQueue;
        fnReset = it->second.resetCommandBuffer;
        fnBegin = it->second.beginCommandBuffer;
        fnEnd = it->second.endCommandBuffer;
        fnBarrier = it->second.cmdPipelineBarrier;
        fnCopy = it->second.cmdCopyBufferToImage;
        fnSubmit = it->second.queueSubmit;
        fnWait = it->second.queueWaitIdle;
    }
    if (!cmd || !q || !fnBegin || !fnEnd || !fnBarrier || !fnCopy || !fnSubmit || !fnWait) return;

    std::lock_guard<std::recursive_mutex> clk(g_copyMu);
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    void *stagingPtr = nullptr;
    VkDeviceSize stagingSz = 0;
    if (!EnsureSharedStaging(device, static_cast<VkDeviceSize>(needed), stagingBuf, stagingPtr, stagingSz)) {
        return;
    }

    const uint8_t *src = static_cast<const uint8_t *>(sb.nbPtr);
    uint8_t *dst = static_cast<uint8_t *>(stagingPtr);
    if ((sb.nbStride <= 0 || static_cast<size_t>(sb.nbStride) == tightPitch) &&
        needed <= sb.nbSize && needed <= static_cast<size_t>(stagingSz)) {
        memcpy(dst, src, needed);
    } else {
        for (uint32_t y = 0; y < sb.height; ++y) {
            size_t srcOff = static_cast<size_t>(y) * (sb.nbStride > 0 ? static_cast<size_t>(sb.nbStride) : tightPitch);
            size_t dstOff = static_cast<size_t>(y) * tightPitch;
            if (srcOff + rowBytes > sb.nbSize || dstOff + rowBytes > static_cast<size_t>(stagingSz)) break;
            memcpy(dst + dstOff, src + srcOff, rowBytes);
        }
    }

    if (fnReset) fnReset(cmd, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (fnBegin(cmd, &bi) != VK_SUCCESS) return;

    VkImageMemoryBarrier b1{};
    b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b1.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.image = sb.image;
    b1.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b1.srcAccessMask = 0;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    fnBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              0, 0, nullptr, 0, nullptr, 1, &b1);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {sb.width, sb.height, 1};
    fnCopy(cmd, stagingBuf, sb.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    VkImageMemoryBarrier b2 = b1;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b2.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b2.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    fnBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
              0, 0, nullptr, 0, nullptr, 1, &b2);

    if (fnEnd(cmd) == VK_SUCCESS) {
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (fnSubmit(q, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || fnWait(q) != VK_SUCCESS) return;
    } else {
        return;
    }
}

bool CopyImageToNb(VkDevice device, const SyncedBuffer &sb) {
    if (!sb.nbPtr || sb.nbSize == 0 ||
        sb.image == VK_NULL_HANDLE ||
        sb.width == 0 || sb.height == 0 || sb.bpp == 0) {
        return false;
    }
    size_t tightPitch = static_cast<size_t>(sb.width) * static_cast<size_t>(sb.bpp);
    size_t needed = tightPitch * static_cast<size_t>(sb.height);
    size_t rowBytes = (sb.nbStride > 0) ? std::min<size_t>(static_cast<size_t>(sb.nbStride), tightPitch) : tightPitch;

    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkQueue q = VK_NULL_HANDLE;
    PFN_vkResetCommandBuffer fnReset = nullptr;
    PFN_vkBeginCommandBuffer fnBegin = nullptr;
    PFN_vkEndCommandBuffer fnEnd = nullptr;
    PFN_vkCmdPipelineBarrier fnBarrier = nullptr;
    PFN_vkCmdCopyImageToBuffer fnCopy = nullptr;
    PFN_vkQueueSubmit fnSubmit = nullptr;
    PFN_vkQueueWaitIdle fnWait = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end()) return false;
        cmd = it->second.copyCmd;
        q = it->second.cachedQueue;
        fnReset = it->second.resetCommandBuffer;
        fnBegin = it->second.beginCommandBuffer;
        fnEnd = it->second.endCommandBuffer;
        fnBarrier = it->second.cmdPipelineBarrier;
        fnCopy = it->second.cmdCopyImageToBuffer;
        fnSubmit = it->second.queueSubmit;
        fnWait = it->second.queueWaitIdle;
    }
    if (!cmd || !q || !fnBegin || !fnEnd || !fnBarrier || !fnCopy || !fnSubmit || !fnWait) return false;

    std::lock_guard<std::recursive_mutex> clk(g_copyMu);
    VkBuffer stagingBuf = VK_NULL_HANDLE;
    void *stagingPtr = nullptr;
    VkDeviceSize stagingSz = 0;
    if (!EnsureSharedStaging(device, static_cast<VkDeviceSize>(needed), stagingBuf, stagingPtr, stagingSz)) {
        return false;
    }

    if (fnReset) fnReset(cmd, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    if (fnBegin(cmd, &bi) != VK_SUCCESS) return false;

    VkImageMemoryBarrier b1{};
    b1.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b1.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
    b1.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b1.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b1.image = sb.image;
    b1.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    b1.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b1.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    fnBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
              0, 0, nullptr, 0, nullptr, 1, &b1);

    VkBufferImageCopy region{};
    region.bufferOffset = 0;
    region.bufferRowLength = 0;
    region.bufferImageHeight = 0;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageOffset = {0, 0, 0};
    region.imageExtent = {sb.width, sb.height, 1};
    fnCopy(cmd, sb.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, stagingBuf, 1, &region);

    VkImageMemoryBarrier b2 = b1;
    b2.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b2.newLayout = VK_IMAGE_LAYOUT_GENERAL;
    b2.srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b2.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    fnBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
              0, 0, nullptr, 0, nullptr, 1, &b2);

    if (fnEnd(cmd) == VK_SUCCESS) {
        VkSubmitInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        si.commandBufferCount = 1;
        si.pCommandBuffers = &cmd;
        if (fnSubmit(q, 1, &si, VK_NULL_HANDLE) != VK_SUCCESS || fnWait(q) != VK_SUCCESS) return false;
    } else {
        return false;
    }

    const uint8_t *src = static_cast<const uint8_t *>(stagingPtr);
    uint8_t *dst = static_cast<uint8_t *>(sb.nbPtr);
    if ((sb.nbStride <= 0 || static_cast<size_t>(sb.nbStride) == tightPitch) &&
        needed <= sb.nbSize && needed <= static_cast<size_t>(stagingSz)) {
        memcpy(dst, src, needed);
    } else {
        for (uint32_t y = 0; y < sb.height; ++y) {
            size_t srcOff = static_cast<size_t>(y) * tightPitch;
            size_t dstOff = static_cast<size_t>(y) * (sb.nbStride > 0 ? static_cast<size_t>(sb.nbStride) : tightPitch);
            if (srcOff + rowBytes > static_cast<size_t>(stagingSz) || dstOff + rowBytes > sb.nbSize) break;
            memcpy(dst + dstOff, src + srcOff, rowBytes);
        }
    }
    return true;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_BindImageMemory(
    VkDevice device, VkImage image, VkDeviceMemory memory, VkDeviceSize memoryOffset) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    PFN_vkBindImageMemory fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.bindImageMemory;
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = fn(device, image, memory, memoryOffset);
    if (res == VK_SUCCESS && g_isVenus) {
        SyncedBuffer sb{};
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_devices.find(device);
            if (it != g_devices.end()) {
                auto mit = it->second.memSynced.find(memory);
                if (mit != it->second.memSynced.end()) {
                    mit->second.image = image;
                    auto dit = it->second.imgDims.find(image);
                    if (dit != it->second.imgDims.end()) {
                        mit->second.width = dit->second.width;
                        mit->second.height = dit->second.height;
                        mit->second.bpp = dit->second.bpp;
                        mit->second.writable = dit->second.writable;
                    }
                    mit->second.dirty = mit->second.writable;
                    for (auto oit = it->second.imgSynced.begin(); oit != it->second.imgSynced.end(); ) {
                        if (oit->first != image && oit->second.nbPtr == mit->second.nbPtr) {
                            oit = it->second.imgSynced.erase(oit);
                        } else {
                            ++oit;
                        }
                    }
                    it->second.imgSynced[image] = mit->second;
                    auto pmit = it->second.poolMemToIno.find(memory);
                    if (pmit != it->second.poolMemToIno.end()) {
                        auto oldIp = it->second.imgToPoolMem.find(image);
                        if (oldIp == it->second.imgToPoolMem.end()) {
                            it->second.imgToPoolMem[image] = memory;
                            auto pit = it->second.inoToPool.find(pmit->second);
                            if (pit != it->second.inoToPool.end() && pit->second.mem == memory) {
                                pit->second.boundImages++;
                            }
                        }
                    }
                    sb = mit->second;
                    found = true;
                }
            }
        }
        if (found) CopyNbToImage(device, sb);
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_BindImageMemory2(
    VkDevice device, uint32_t bindInfoCount, const VkBindImageMemoryInfo *pBindInfos) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    PFN_vkBindImageMemory2 fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.bindImageMemory2;
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    VkResult res = fn(device, bindInfoCount, pBindInfos);
    if (res == VK_SUCCESS && g_isVenus && pBindInfos) {
        std::vector<SyncedBuffer> toUpload;
        {
            std::lock_guard<std::mutex> lk(g_mu);
            auto it = g_devices.find(device);
            if (it != g_devices.end()) {
                for (uint32_t i = 0; i < bindInfoCount; ++i) {
                    auto mit = it->second.memSynced.find(pBindInfos[i].memory);
                    if (mit != it->second.memSynced.end()) {
                        VkImage img = pBindInfos[i].image;
                        mit->second.image = img;
                        auto dit = it->second.imgDims.find(img);
                        if (dit != it->second.imgDims.end()) {
                            mit->second.width = dit->second.width;
                            mit->second.height = dit->second.height;
                            mit->second.bpp = dit->second.bpp;
                            mit->second.writable = dit->second.writable;
                        }
                        mit->second.dirty = mit->second.writable;
                        for (auto oit = it->second.imgSynced.begin(); oit != it->second.imgSynced.end(); ) {
                            if (oit->first != img && oit->second.nbPtr == mit->second.nbPtr) {
                                oit = it->second.imgSynced.erase(oit);
                            } else {
                                ++oit;
                            }
                        }
                        it->second.imgSynced[img] = mit->second;
                        auto pmit = it->second.poolMemToIno.find(pBindInfos[i].memory);
                        if (pmit != it->second.poolMemToIno.end()) {
                            auto oldIp = it->second.imgToPoolMem.find(img);
                            if (oldIp == it->second.imgToPoolMem.end()) {
                                it->second.imgToPoolMem[img] = pBindInfos[i].memory;
                                auto pit = it->second.inoToPool.find(pmit->second);
                                if (pit != it->second.inoToPool.end() && pit->second.mem == pBindInfos[i].memory) {
                                    pit->second.boundImages++;
                                }
                            }
                        }
                        toUpload.push_back(mit->second);
                    }
                }
            }
        }
        for (const auto &sb : toUpload) CopyNbToImage(device, sb);
    }
    return res;
}

void SyncDirtyWritableImages(VkDevice device, const char *reason, bool alreadyIdle = false) {
    if (!g_isVenus) return;
    std::lock_guard<std::recursive_mutex> clk(g_copyMu);
    PFN_vkDeviceWaitIdle fnWait = nullptr;
    std::vector<SyncedBuffer> toSync;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it == g_devices.end()) return;
        fnWait = it->second.deviceWaitIdle;
        for (auto &kv : it->second.imgSynced) {
            if (kv.second.writable && kv.second.dirty) {
                toSync.push_back(kv.second);
                kv.second.dirty = false;
            }
        }
    }
    if (toSync.empty()) return;
    static int syncLogCnt = 0;
    if (syncLogCnt++ < 6) {
        fprintf(stderr, "hmos7-vk: SyncDirtyWritableImages(%s) count=%zu\n", reason, toSync.size());
        fflush(stderr);
    }
    if (fnWait && !alreadyIdle) {
        std::lock_guard<std::recursive_mutex> clk(g_copyMu);
        fnWait(device);
    }
    for (const auto &sb : toSync) {
        if (!CopyImageToNb(device, sb)) {
            std::lock_guard<std::mutex> lk(g_mu);
            g_devices.at(device).imgSynced.at(sb.image).dirty = true;
        }
    }
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_QueueSubmit(
    VkQueue queue, uint32_t submitCount, const VkSubmitInfo *pSubmits, VkFence fence) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    PFN_vkQueueSubmit fn = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto qit = g_queueToDev.find(queue);
        if (qit != g_queueToDev.end()) {
            dev = qit->second;
            auto dit = g_devices.find(dev);
            if (dit != g_devices.end()) fn = dit->second.queueSubmit;
        }
    }
    if (!fn) return VK_ERROR_DEVICE_LOST;
    VkResult res = VK_ERROR_DEVICE_LOST;
    res = fn(queue, submitCount, pSubmits, fence);
    if (g_isVenus && res == VK_SUCCESS && dev != VK_NULL_HANDLE) {
        std::lock_guard<std::mutex> lk(g_mu);
        auto dit = g_devices.find(dev);
        if (dit != g_devices.end()) {
            for (auto &kv : dit->second.imgSynced) {
                if (kv.second.writable) kv.second.dirty = true;
            }
        }
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_WaitForFences(
    VkDevice device, uint32_t fenceCount, const VkFence *pFences, VkBool32 waitAll, uint64_t timeout) {
    PFN_vkWaitForFences fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.waitForFences;
    }
    if (!fn) return VK_ERROR_DEVICE_LOST;
    VkResult res = fn(device, fenceCount, pFences, waitAll, timeout);
    if (g_isVenus && res == VK_SUCCESS) {
        SyncDirtyWritableImages(device, "WaitForFences");
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_QueueWaitIdle(VkQueue queue) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    PFN_vkQueueWaitIdle fn = nullptr;
    VkDevice dev = VK_NULL_HANDLE;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto qit = g_queueToDev.find(queue);
        if (qit != g_queueToDev.end()) {
            dev = qit->second;
            auto dit = g_devices.find(dev);
            if (dit != g_devices.end()) fn = dit->second.queueWaitIdle;
        }
    }
    if (!fn) return VK_ERROR_DEVICE_LOST;
    VkResult res = VK_ERROR_DEVICE_LOST;
    res = fn(queue);
    if (g_isVenus && res == VK_SUCCESS && dev != VK_NULL_HANDLE) {
        SyncDirtyWritableImages(dev, "QueueWaitIdle");
    }
    return res;
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_DeviceWaitIdle(VkDevice device) {
    std::unique_lock<std::recursive_mutex> copyLock(g_copyMu, std::defer_lock);
    if (g_isVenus) copyLock.lock();
    PFN_vkDeviceWaitIdle fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.deviceWaitIdle;
    }
    if (!fn) return VK_ERROR_DEVICE_LOST;
    VkResult res = VK_ERROR_DEVICE_LOST;
    res = fn(device);
    if (g_isVenus && res == VK_SUCCESS) {
        SyncDirtyWritableImages(device, "DeviceWaitIdle", true);
    }
    return res;
}

VKAPI_ATTR void VKAPI_CALL wrap_CmdPipelineBarrier(
    VkCommandBuffer commandBuffer,
    VkPipelineStageFlags srcStageMask,
    VkPipelineStageFlags dstStageMask,
    VkDependencyFlags dependencyFlags,
    uint32_t memoryBarrierCount,
    const VkMemoryBarrier *pMemoryBarriers,
    uint32_t bufferMemoryBarrierCount,
    const VkBufferMemoryBarrier *pBufferMemoryBarriers,
    uint32_t imageMemoryBarrierCount,
    const VkImageMemoryBarrier *pImageMemoryBarriers) {
    if (!g_venusCmdPipelineBarrier) return;
    if (g_isVenus && imageMemoryBarrierCount > 0 && pImageMemoryBarriers) {
        std::vector<VkImageMemoryBarrier> imgs(pImageMemoryBarriers, pImageMemoryBarriers + imageMemoryBarrierCount);
        for (auto &b : imgs) {
            b.oldLayout = SanitizeVenusLayout(b.oldLayout);
            b.newLayout = SanitizeVenusLayout(b.newLayout);
        }
        g_venusCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                                  memoryBarrierCount, pMemoryBarriers,
                                  bufferMemoryBarrierCount, pBufferMemoryBarriers,
                                  imageMemoryBarrierCount, imgs.data());
        return;
    }
    g_venusCmdPipelineBarrier(commandBuffer, srcStageMask, dstStageMask, dependencyFlags,
                              memoryBarrierCount, pMemoryBarriers,
                              bufferMemoryBarrierCount, pBufferMemoryBarriers,
                              imageMemoryBarrierCount, pImageMemoryBarriers);
}

VKAPI_ATTR void VKAPI_CALL wrap_CmdPipelineBarrier2(
    VkCommandBuffer commandBuffer,
    const VkDependencyInfo *pDependencyInfo) {
    if (!g_venusCmdPipelineBarrier2) return;
    if (g_isVenus && pDependencyInfo && pDependencyInfo->imageMemoryBarrierCount > 0 &&
        pDependencyInfo->pImageMemoryBarriers) {
        VkDependencyInfo copy = *pDependencyInfo;
        std::vector<VkImageMemoryBarrier2> imgs(
            pDependencyInfo->pImageMemoryBarriers,
            pDependencyInfo->pImageMemoryBarriers + pDependencyInfo->imageMemoryBarrierCount);
        for (auto &b : imgs) {
            b.oldLayout = SanitizeVenusLayout(b.oldLayout);
            b.newLayout = SanitizeVenusLayout(b.newLayout);
        }
        copy.pImageMemoryBarriers = imgs.data();
        g_venusCmdPipelineBarrier2(commandBuffer, &copy);
        return;
    }
    g_venusCmdPipelineBarrier2(commandBuffer, pDependencyInfo);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateRenderPass(
    VkDevice device,
    const VkRenderPassCreateInfo *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkRenderPass *pRenderPass) {
    PFN_vkCreateRenderPass fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.createRenderPass;
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_isVenus && pCreateInfo && pCreateInfo->attachmentCount > 0 && pCreateInfo->pAttachments) {
        VkRenderPassCreateInfo copy = *pCreateInfo;
        std::vector<VkAttachmentDescription> atts(
            pCreateInfo->pAttachments, pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
        for (auto &a : atts) {
            a.initialLayout = SanitizeVenusLayout(a.initialLayout);
            a.finalLayout = SanitizeVenusLayout(a.finalLayout);
        }
        copy.pAttachments = atts.data();
        return fn(device, &copy, pAllocator, pRenderPass);
    }
    return fn(device, pCreateInfo, pAllocator, pRenderPass);
}

VKAPI_ATTR VkResult VKAPI_CALL wrap_CreateRenderPass2(
    VkDevice device,
    const VkRenderPassCreateInfo2 *pCreateInfo,
    const VkAllocationCallbacks *pAllocator,
    VkRenderPass *pRenderPass) {
    PFN_vkCreateRenderPass2 fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) fn = it->second.createRenderPass2;
    }
    if (!fn) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_isVenus && pCreateInfo && pCreateInfo->attachmentCount > 0 && pCreateInfo->pAttachments) {
        VkRenderPassCreateInfo2 copy = *pCreateInfo;
        std::vector<VkAttachmentDescription2> atts(
            pCreateInfo->pAttachments, pCreateInfo->pAttachments + pCreateInfo->attachmentCount);
        for (auto &a : atts) {
            a.initialLayout = SanitizeVenusLayout(a.initialLayout);
            a.finalLayout = SanitizeVenusLayout(a.finalLayout);
        }
        copy.pAttachments = atts.data();
        return fn(device, &copy, pAllocator, pRenderPass);
    }
    return fn(device, pCreateInfo, pAllocator, pRenderPass);
}

PFN_vkVoidFunction LookupDeviceWrapped(const char *pName) {
    if (!pName) return nullptr;
    if (strcmp(pName, "vkGetDeviceProcAddr") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetDeviceProcAddr);
    if (strcmp(pName, "vkDestroyDevice") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_DestroyDevice);
    if (strcmp(pName, "vkGetDeviceQueue") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetDeviceQueue);
    if (strcmp(pName, "vkGetDeviceQueue2") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetDeviceQueue2);
    if (strcmp(pName, "vkQueueSubmit") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_QueueSubmit);
    if (strcmp(pName, "vkWaitForFences") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_WaitForFences);
    if (strcmp(pName, "vkQueueWaitIdle") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_QueueWaitIdle);
    if (strcmp(pName, "vkDeviceWaitIdle") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_DeviceWaitIdle);
    if (strcmp(pName, "vkCmdBeginRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_CmdBeginRenderPass);
    if (strcmp(pName, "vkCmdPipelineBarrier") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_CmdPipelineBarrier);
    if (strcmp(pName, "vkCmdPipelineBarrier2") == 0 || strcmp(pName, "vkCmdPipelineBarrier2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_CmdPipelineBarrier2);
    if (strcmp(pName, "vkCreateRenderPass") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateRenderPass);
    if (strcmp(pName, "vkCreateRenderPass2") == 0 || strcmp(pName, "vkCreateRenderPass2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateRenderPass2);
    if (strcmp(pName, "vkBindImageMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_BindImageMemory);
    if (strcmp(pName, "vkBindImageMemory2") == 0 || strcmp(pName, "vkBindImageMemory2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_BindImageMemory2);
    if (strcmp(pName, "vkCreateSemaphore") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateSemaphore);
    if (strcmp(pName, "vkGetSemaphoreFdKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetSemaphoreFdKHR);
    if (strcmp(pName, "vkImportSemaphoreFdKHR") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_ImportSemaphoreFdKHR);
    if (strcmp(pName, "vkGetNativeBufferPropertiesOHOS") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetNativeBufferPropertiesOHOS);
    if (strcmp(pName, "vkGetMemoryNativeBufferOHOS") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetMemoryNativeBufferOHOS);
    if (strcmp(pName, "vkCreateImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateImage);
    if (strcmp(pName, "vkDestroyImage") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_DestroyImage);
    if (strcmp(pName, "vkAllocateMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_AllocateMemory);
    if (strcmp(pName, "vkFreeMemory") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_FreeMemory);
    if (strcmp(pName, "vkCreateImageView") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateImageView);
    if (strcmp(pName, "vkCreateSamplerYcbcrConversion") == 0 ||
        strcmp(pName, "vkCreateSamplerYcbcrConversionKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateSamplerYcbcrConversion);
    if (strcmp(pName, "vkGetSwapchainGrallocUsageOHOS") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetSwapchainGrallocUsageOHOS);
    if (strcmp(pName, "vkAcquireImageOHOS") == 0) return reinterpret_cast<PFN_vkVoidFunction>(wrap_AcquireImageOHOS);
    if (strcmp(pName, "vkQueueSignalReleaseImageOHOS") == 0 ||
        strcmp(pName, "vkGetNativeFenceFdOpenHarmony") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_QueueSignalReleaseImageOHOS);
    if (strcmp(pName, "vkSetNativeFenceFdOpenHarmony") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_SetNativeFenceFdOpenHarmony);
    return nullptr;
}

VKAPI_ATTR void VKAPI_CALL wrap_GetPhysicalDeviceExternalSemaphoreProperties(
    VkPhysicalDevice physicalDevice,
    const VkPhysicalDeviceExternalSemaphoreInfo *pExternalSemaphoreInfo,
    VkExternalSemaphoreProperties *pExternalSemaphoreProperties) {
    if (pExternalSemaphoreInfo && pExternalSemaphoreProperties &&
        pExternalSemaphoreInfo->handleType == VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT) {
        pExternalSemaphoreProperties->exportFromImportedHandleTypes =
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        pExternalSemaphoreProperties->compatibleHandleTypes =
            VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT;
        pExternalSemaphoreProperties->externalSemaphoreFeatures =
            VK_EXTERNAL_SEMAPHORE_FEATURE_EXPORTABLE_BIT |
            VK_EXTERNAL_SEMAPHORE_FEATURE_IMPORTABLE_BIT;
        return;
    }
    PFN_vkGetPhysicalDeviceExternalSemaphoreProperties fn = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        if (auto *ii = FindInstanceByPhys(physicalDevice)) fn = ii->getExtSemProps;
    }
    if (fn) fn(physicalDevice, pExternalSemaphoreInfo, pExternalSemaphoreProperties);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL wrap_GetDeviceProcAddr(VkDevice device, const char *pName) {
    if (auto fn = LookupDeviceWrapped(pName)) return fn;
    PFN_vkGetDeviceProcAddr gdpa = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_mu);
        auto it = g_devices.find(device);
        if (it != g_devices.end()) gdpa = it->second.getDeviceProcAddr;
    }
    return gdpa ? gdpa(device, pName) : nullptr;
}

} // namespace

extern "C" {

VKAPI_ATTR VkResult VKAPI_CALL vk_icdNegotiateLoaderICDInterfaceVersion(uint32_t *pSupportedVersion) {
    if (!EnsureSwiftShader()) return VK_ERROR_INITIALIZATION_FAILED;
    if (g_swNegotiate) return g_swNegotiate(pSupportedVersion);
    if (pSupportedVersion && *pSupportedVersion > 5) *pSupportedVersion = 5;
    return VK_SUCCESS;
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *pName) {
    if (!pName || !EnsureSwiftShader()) return nullptr;
    if (strcmp(pName, "vkGetInstanceProcAddr") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(vk_icdGetInstanceProcAddr);
    if (strcmp(pName, "vkCreateInstance") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateInstance);
    if (strcmp(pName, "vkDestroyInstance") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_DestroyInstance);
    if (strcmp(pName, "vkEnumeratePhysicalDevices") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_EnumeratePhysicalDevices);
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_EnumerateDeviceExtensionProperties);
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFeatures);
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceFeatures2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFeatures2);
    if (strcmp(pName, "vkGetPhysicalDeviceFormatProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFormatProperties);
    if (strcmp(pName, "vkGetPhysicalDeviceFormatProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceFormatProperties2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFormatProperties2);
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceProperties2);
    if (strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceImageFormatProperties2);
    if (strcmp(pName, "vkGetPhysicalDeviceExternalSemaphoreProperties") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceExternalSemaphorePropertiesKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceExternalSemaphoreProperties);
    if (strcmp(pName, "vkCreateDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateDevice);
    if (auto dfn = LookupDeviceWrapped(pName)) return dfn;
    return g_swIcdGetInstanceProcAddr(instance, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetPhysicalDeviceProcAddr(VkInstance instance, const char *pName) {
    if (!pName || !EnsureSwiftShader()) return nullptr;
    if (strcmp(pName, "vkEnumerateDeviceExtensionProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_EnumerateDeviceExtensionProperties);
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFeatures);
    if (strcmp(pName, "vkGetPhysicalDeviceFeatures2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceFeatures2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFeatures2);
    if (strcmp(pName, "vkGetPhysicalDeviceFormatProperties") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFormatProperties);
    if (strcmp(pName, "vkGetPhysicalDeviceFormatProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceFormatProperties2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceFormatProperties2);
    if (strcmp(pName, "vkGetPhysicalDeviceProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceProperties2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceProperties2);
    if (strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties2") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceImageFormatProperties2KHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceImageFormatProperties2);
    if (strcmp(pName, "vkGetPhysicalDeviceExternalSemaphoreProperties") == 0 ||
        strcmp(pName, "vkGetPhysicalDeviceExternalSemaphorePropertiesKHR") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_GetPhysicalDeviceExternalSemaphoreProperties);
    if (strcmp(pName, "vkCreateDevice") == 0)
        return reinterpret_cast<PFN_vkVoidFunction>(wrap_CreateDevice);
    if (g_swIcdGetPhysicalDeviceProcAddr) return g_swIcdGetPhysicalDeviceProcAddr(instance, pName);
    return g_swIcdGetInstanceProcAddr(instance, pName);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vkGetInstanceProcAddr(VkInstance instance, const char *pName) {
    return vk_icdGetInstanceProcAddr(instance, pName);
}

} // extern "C"
