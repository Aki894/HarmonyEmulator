#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Linux drm/virtgpu_drm.h ABI */
struct drm_virtgpu_getparam {
    uint64_t param;
    uint64_t value;
};

#define DRM_IOCTL_BASE 'd'
#define DRM_COMMAND_BASE 0x40
#define DRM_VIRTGPU_GETPARAM 0x03
#define DRM_IOCTL_VIRTGPU_GETPARAM \
    _IOWR(DRM_IOCTL_BASE, DRM_COMMAND_BASE + DRM_VIRTGPU_GETPARAM, struct drm_virtgpu_getparam)

#define VIRTGPU_PARAM_3D_FEATURES 1
#define VIRTGPU_PARAM_CAPSET_QUERY_FIX 2
#define VIRTGPU_PARAM_RESOURCE_BLOB 3
#define VIRTGPU_PARAM_HOST_VISIBLE 4
#define VIRTGPU_PARAM_CROSS_DEVICE 5
#define VIRTGPU_PARAM_CONTEXT_INIT 6
#define VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs 7
#define VIRTGPU_PARAM_EXPLICIT_DEBUG_NAME 8

static void query(int fd, const char *name, uint64_t param) {
    uint64_t val = 0;
    struct drm_virtgpu_getparam gp = { .param = param, .value = (uint64_t)(uintptr_t)&val };
    int rc = ioctl(fd, DRM_IOCTL_VIRTGPU_GETPARAM, &gp);
    if (rc == 0) {
        printf("%-30s = 0x%llx (%llu)\n", name, (unsigned long long)val, (unsigned long long)val);
    } else {
        printf("%-30s = ERR %d (%s)\n", name, errno, strerror(errno));
    }
}

int main(void) {
    const char *dev = "/dev/dri/renderD128";
    int fd = open(dev, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        dev = "/dev/dri/card0";
        fd = open(dev, O_RDWR | O_CLOEXEC);
    }
    if (fd < 0) {
        perror("open drm");
        return 1;
    }
    printf("Opened %s (fd=%d)\n", dev, fd);
    query(fd, "3D_FEATURES", VIRTGPU_PARAM_3D_FEATURES);
    query(fd, "CAPSET_QUERY_FIX", VIRTGPU_PARAM_CAPSET_QUERY_FIX);
    query(fd, "RESOURCE_BLOB", VIRTGPU_PARAM_RESOURCE_BLOB);
    query(fd, "HOST_VISIBLE", VIRTGPU_PARAM_HOST_VISIBLE);
    query(fd, "CROSS_DEVICE", VIRTGPU_PARAM_CROSS_DEVICE);
    query(fd, "CONTEXT_INIT", VIRTGPU_PARAM_CONTEXT_INIT);
    query(fd, "SUPPORTED_CAPSET_IDs", VIRTGPU_PARAM_SUPPORTED_CAPSET_IDs);
    close(fd);
    return 0;
}
