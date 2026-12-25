#define _GNU_SOURCE
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <poll.h>
#include <pthread.h>
#include <limits.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* 16-byte little-endian protocol over virtio-serial "hmos.agent0" */
#define HMOS_AGENT_MAGIC 0x484Du /* 'H' 'M' */

#define EVT_MOVE         1
#define EVT_BUTTON       2
#define EVT_SCROLL       3
#define EVT_PING         4
#define EVT_SET_CURSOR   5
#define EVT_QUERY_CURSOR 6

typedef struct __attribute__((packed)) {
    uint16_t magic;
    uint8_t  type;
    uint8_t  flags; /* button: bit0=down, bits1..3=btn(0=left,1=mid,2=right) */
    int32_t  x;
    int32_t  y;
    int16_t  dx;    /* scroll horizontal (x10) */
    int16_t  dy;    /* scroll vertical (x10) */
} HmosAgentPacket;

/* OH_Input enums from oh_input_manager.h */
enum {
    MOUSE_ACTION_CANCEL = 0,
    MOUSE_ACTION_MOVE = 1,
    MOUSE_ACTION_BUTTON_DOWN = 2,
    MOUSE_ACTION_BUTTON_UP = 3,
    MOUSE_ACTION_AXIS_BEGIN = 4,
    MOUSE_ACTION_AXIS_UPDATE = 5,
    MOUSE_ACTION_AXIS_END = 6,
};

enum {
    MOUSE_AXIS_SCROLL_VERTICAL = 0,
    MOUSE_AXIS_SCROLL_HORIZONTAL = 1,
};

enum {
    MOUSE_BUTTON_NONE = -1,
    MOUSE_BUTTON_LEFT = 0,
    MOUSE_BUTTON_MIDDLE = 1,
    MOUSE_BUTTON_RIGHT = 2,
    MOUSE_BUTTON_FORWARD = 3,
    MOUSE_BUTTON_BACK = 4,
};

struct Input_MouseEvent;

static struct Input_MouseEvent *(*p_CreateMouseEvent)(void);
static void (*p_DestroyMouseEvent)(struct Input_MouseEvent **);
static void (*p_SetAction)(struct Input_MouseEvent *, int32_t);
static void (*p_SetDisplayX)(struct Input_MouseEvent *, int32_t);
static void (*p_SetDisplayY)(struct Input_MouseEvent *, int32_t);
static void (*p_SetButton)(struct Input_MouseEvent *, int32_t);
static void (*p_SetAxisType)(struct Input_MouseEvent *, int32_t);
static void (*p_SetAxisValue)(struct Input_MouseEvent *, float);
static void (*p_SetActionTime)(struct Input_MouseEvent *, int64_t);
static int32_t (*p_InjectMouseEvent)(const struct Input_MouseEvent *);
static int32_t (*p_InjectMouseEventGlobal)(const struct Input_MouseEvent *);
static int32_t (*p_SetPointerVisible)(int visible);
static int32_t (*p_GetPointerStyle)(int32_t windowId, int32_t *pointerStyle);
static int32_t g_held_button = MOUSE_BUTTON_NONE;
static unsigned g_pressed_buttons;
static unsigned g_active_axes;
static int32_t g_last_x, g_last_y;

/* Interpose OHOS::MMI::InputManagerImpl::SimulateInputEvent(shared_ptr<PointerEvent>, bool, int32_t)
 * so libohinput.so's call uses isNativeInject=false (ohos.permission.INJECT_INPUT_EVENT) instead of
 * triggering the interactive CONTROL_DEVICE "允许使用您的屏幕？" dialog. */
__attribute__((visibility("default")))
int32_t _ZN4OHOS3MMI16InputManagerImpl18SimulateInputEventENSt3__h10shared_ptrINS0_12PointerEventEEEbi(
    void *self, void *ev_sp, int isNativeInject, int useCoordinate) {
    static int32_t (*real_fn)(void *, void *, int, int) = NULL;
    (void)isNativeInject;
    int32_t (*fn)(void *, void *, int, int) = __atomic_load_n(&real_fn, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = (int32_t (*)(void *, void *, int, int))dlsym(
            RTLD_NEXT,
            "_ZN4OHOS3MMI16InputManagerImpl18SimulateInputEventENSt3__h10shared_ptrINS0_12PointerEventEEEbi");
        if (!fn) return -1;
        __atomic_store_n(&real_fn, fn, __ATOMIC_RELEASE);
    }
    return fn(self, ev_sp, 0, useCoordinate);
}

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000LL + ts.tv_nsec / 1000LL;
}

static int load_ohinput(void) {
    void *h = dlopen("/system/lib64/ndk/libohinput.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) {
        h = dlopen("libohinput.so", RTLD_NOW | RTLD_GLOBAL);
    }
    if (!h) {
        fprintf(stderr, "hmos-input-agent: dlopen libohinput.so failed: %s\n", dlerror());
        return -1;
    }
    p_CreateMouseEvent = dlsym(h, "OH_Input_CreateMouseEvent");
    p_DestroyMouseEvent = dlsym(h, "OH_Input_DestroyMouseEvent");
    p_SetAction = dlsym(h, "OH_Input_SetMouseEventAction");
    p_SetDisplayX = dlsym(h, "OH_Input_SetMouseEventDisplayX");
    p_SetDisplayY = dlsym(h, "OH_Input_SetMouseEventDisplayY");
    p_SetButton = dlsym(h, "OH_Input_SetMouseEventButton");
    p_SetAxisType = dlsym(h, "OH_Input_SetMouseEventAxisType");
    p_SetAxisValue = dlsym(h, "OH_Input_SetMouseEventAxisValue");
    p_SetActionTime = dlsym(h, "OH_Input_SetMouseEventActionTime");
    p_InjectMouseEvent = dlsym(h, "OH_Input_InjectMouseEvent");
    p_InjectMouseEventGlobal = dlsym(h, "OH_Input_InjectMouseEventGlobal");
    p_SetPointerVisible = dlsym(h, "OH_Input_SetPointerVisible");
    p_GetPointerStyle = dlsym(h, "OH_Input_GetPointerStyle");

    if (!p_CreateMouseEvent || !p_DestroyMouseEvent || !p_SetAction ||
        !p_SetDisplayX || !p_SetDisplayY || !p_SetButton ||
        !p_SetAxisType || !p_SetAxisValue || !p_InjectMouseEvent) {
        fprintf(stderr, "hmos-input-agent: missing required OH_Input symbols\n");
        return -1;
    }
    return 0;
}

static int64_t g_last_awake_us = 0;
static int64_t g_last_unlock_fallback_us = 0;

static int g_awake_running;

static void *run_cmd_bg(void *arg) {
    const char *cmd = arg;
    struct rlimit limit;
    unsigned long max_fd = 1024;
    if (getrlimit(RLIMIT_NOFILE, &limit) == 0 && limit.rlim_max != RLIM_INFINITY) {
        max_fd = limit.rlim_max > INT_MAX ? INT_MAX : (unsigned long)limit.rlim_max;
    }
    pid_t pid = fork();
    if (pid == 0) {
        if (setpgid(0, 0) != 0) _exit(127);
#ifdef SYS_close_range
        if (syscall(SYS_close_range, 3u, UINT_MAX, 0u) != 0)
#endif
        {
            for (unsigned long fd = 3; fd < max_fd; ++fd) close((int)fd);
        }
        execl("/system/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    if (pid > 0) {
        /* Bound even a hung power service; the shell and its commands share a group. */
        int64_t deadline = now_us() + 10000000LL;
        pid_t result;
        do {
            result = waitpid(pid, NULL, WNOHANG);
            if (result == pid || (result < 0 && errno != EINTR)) break;
            if (now_us() >= deadline) {
                if (kill(-pid, SIGKILL) != 0) kill(pid, SIGKILL);
                while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
                break;
            }
            usleep(100000);
        } while (1);
    }
    __atomic_store_n(&g_awake_running, 0, __ATOMIC_RELEASE);
    return NULL;
}

static void keep_screen_awake(void) {
    int64_t now = now_us();
    if (g_last_awake_us != 0 && (now - g_last_awake_us) < 60000000LL) return;
    if (__atomic_exchange_n(&g_awake_running, 1, __ATOMIC_ACQ_REL)) return;
    g_last_awake_us = now;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr) != 0) {
        __atomic_store_n(&g_awake_running, 0, __ATOMIC_RELEASE);
        return;
    }
    pthread_t thread;
    int rc = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (rc == 0) {
        rc = pthread_create(&thread, &attr, run_cmd_bg,
            (void *)"/system/bin/power-shell timeout -o 3600000 >/dev/null 2>&1; /system/bin/power-shell wakeup >/dev/null 2>&1");
    }
    pthread_attr_destroy(&attr);
    if (rc != 0) __atomic_store_n(&g_awake_running, 0, __ATOMIC_RELEASE);
}

static int inject_mouse(int32_t action, int32_t x, int32_t y, int32_t btn, int32_t axis_type, float axis_val) {
    struct Input_MouseEvent *ev = p_CreateMouseEvent();
    if (!ev) return -1;
    p_SetAction(ev, action);
    p_SetDisplayX(ev, x);
    p_SetDisplayY(ev, y);
    if (p_SetButton) p_SetButton(ev, btn);
    if (p_SetAxisType && axis_type >= 0) p_SetAxisType(ev, axis_type);
    if (p_SetAxisValue && axis_type >= 0) p_SetAxisValue(ev, axis_val);
    if (p_SetActionTime) p_SetActionTime(ev, now_us());

    int32_t rc = p_InjectMouseEventGlobal ? p_InjectMouseEventGlobal(ev) : p_InjectMouseEvent(ev);
    if (rc != 0 && p_InjectMouseEventGlobal) {
        rc = p_InjectMouseEvent(ev);
    }
    p_DestroyMouseEvent(&ev);
    return rc;
}

static int find_agent_port(char *out_path, size_t out_sz) {
    DIR *d = opendir("/sys/class/virtio-ports");
    if (!d) return -1;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        char name_path[256];
        snprintf(name_path, sizeof(name_path), "/sys/class/virtio-ports/%s/name", ent->d_name);
        FILE *f = fopen(name_path, "r");
        if (!f) continue;
        char buf[128] = {0};
        if (fgets(buf, sizeof(buf), f)) {
            size_t len = strlen(buf);
            while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r')) buf[--len] = '\0';
            if (strcmp(buf, "hmos.agent0") == 0) {
                fclose(f);
                closedir(d);
                snprintf(out_path, out_sz, "/dev/%s", ent->d_name);
                return 0;
            }
        }
        fclose(f);
    }
    closedir(d);
    return -1;
}

static int wait_port(int fd, short events, int timeout_ms) {
    struct pollfd pfd = {.fd = fd, .events = events};
    int rc;
    do {
        rc = poll(&pfd, 1, timeout_ms);
    } while (rc < 0 && errno == EINTR);
    return rc > 0 && !(pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) &&
           (pfd.revents & events) ? 0 : -1;
}

static ssize_t read_full(int fd, void *buf, size_t n) {
    uint8_t *p = buf;
    size_t got = 0;
    while (got < n) {
        if (wait_port(fd, POLLIN, -1) != 0) return -1;
        ssize_t r = read(fd, p + got, n - got);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            usleep(10000);
            continue;
        }
        if (r <= 0) return r < 0 ? -1 : (ssize_t)got;
        got += (size_t)r;
    }
    return (ssize_t)got;
}

static int write_reply(int fd, const void *buf, size_t n) {
    const uint8_t *p = buf;
    int64_t deadline = now_us() + 250000;
    while (n > 0) {
        int64_t remaining = deadline - now_us();
        if (remaining <= 0 || wait_port(fd, POLLOUT, (int)((remaining + 999) / 1000)) != 0) return -1;
        ssize_t w = write(fd, p, n);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            usleep(1000);
            continue;
        }
        if (w <= 0) return -1;
        p += w;
        n -= (size_t)w;
    }
    return 0;
}

static void scroll_axis(int32_t axis, uint8_t phase, int16_t delta) {
    unsigned bit = 1u << axis;
    float value = (float)delta / 10.0f;
    if (phase == 3 || phase == 0) {
        if ((g_active_axes & bit) != 0 &&
            inject_mouse(MOUSE_ACTION_AXIS_END, g_last_x, g_last_y, MOUSE_BUTTON_NONE, axis, 0.0f) == 0) {
            g_active_axes &= ~bit;
        }
        if (phase == 3) return;
    }
    if (delta == 0 && !(phase == 1 && axis == MOUSE_AXIS_SCROLL_VERTICAL)) return;
    if (!(g_active_axes & bit)) {
        if (inject_mouse(MOUSE_ACTION_AXIS_BEGIN, g_last_x, g_last_y, MOUSE_BUTTON_NONE, axis, value) != 0) return;
        g_active_axes |= bit;
    }
    if (phase != 1) {
        inject_mouse(MOUSE_ACTION_AXIS_UPDATE, g_last_x, g_last_y, MOUSE_BUTTON_NONE, axis, value);
    }
    if (phase == 0) scroll_axis(axis, 3, 0);
}

static void reset_input(void) {
    for (int btn = MOUSE_BUTTON_LEFT; btn <= MOUSE_BUTTON_BACK; ++btn) {
        if (g_pressed_buttons & (1u << btn)) {
            inject_mouse(MOUSE_ACTION_BUTTON_UP, g_last_x, g_last_y, btn, -1, 0.0f);
        }
    }
    g_last_unlock_fallback_us = 0;
    g_pressed_buttons = 0;
    g_held_button = MOUSE_BUTTON_NONE;
    scroll_axis(MOUSE_AXIS_SCROLL_VERTICAL, 3, 0);
    scroll_axis(MOUSE_AXIS_SCROLL_HORIZONTAL, 3, 0);
    g_active_axes = 0;
    if (p_SetPointerVisible) p_SetPointerVisible(1);
}

static int handle_packet(int fd, const HmosAgentPacket *pkt) {
    if (pkt->magic != HMOS_AGENT_MAGIC) return -1;
    if (pkt->type >= EVT_MOVE && pkt->type <= EVT_SCROLL) {
        g_last_x = pkt->x;
        g_last_y = pkt->y;
    }

    switch (pkt->type) {
    case EVT_MOVE:
        inject_mouse(MOUSE_ACTION_MOVE, pkt->x, pkt->y, g_held_button, -1, 0.0f);
        break;
    case EVT_BUTTON: {
        int down = (pkt->flags & 0x01) != 0;
        int btn = (pkt->flags >> 1) & 0x07;
        if (btn > MOUSE_BUTTON_BACK) break;
        int rc = inject_mouse(down ? MOUSE_ACTION_BUTTON_DOWN : MOUSE_ACTION_BUTTON_UP, pkt->x, pkt->y, btn, -1, 0.0f);
        if (rc == 0) {
            if (down) {
                g_pressed_buttons |= 1u << btn;
                g_held_button = btn;
                keep_screen_awake();
            } else {
                g_pressed_buttons &= ~(1u << btn);
                if (g_held_button == btn) {
                    g_held_button = MOUSE_BUTTON_NONE;
                    for (int held = MOUSE_BUTTON_LEFT; held <= MOUSE_BUTTON_BACK; ++held) {
                        if (g_pressed_buttons & (1u << held)) g_held_button = held;
                    }
                }
            }
        } else if (down && rc == 201) {
            int64_t now = now_us();
            if (g_last_unlock_fallback_us == 0 || (now - g_last_unlock_fallback_us) >= 1000000LL) {
                g_last_unlock_fallback_us = now;
                const char lock_msg[4] = {'L', 'O', 'C', 'K'};
                return write_reply(fd, lock_msg, sizeof(lock_msg));
            }
        }
        break;
    }
    case EVT_SCROLL: {
        if (pkt->flags <= 3) {
            scroll_axis(MOUSE_AXIS_SCROLL_VERTICAL, pkt->flags, pkt->dy);
            scroll_axis(MOUSE_AXIS_SCROLL_HORIZONTAL, pkt->flags, pkt->dx);
        }
        break;
    }
    case EVT_PING: {
        const char pong[4] = {'P', 'O', 'N', 'G'};
        return write_reply(fd, pong, sizeof(pong));
    }
    case EVT_SET_CURSOR: {
        if (p_SetPointerVisible) {
            int vis = (pkt->flags & 0x01) != 0;
            p_SetPointerVisible(vis);
        }
        break;
    }
    case EVT_QUERY_CURSOR: {
        int32_t style = 0;
        if (p_GetPointerStyle) {
            if (p_GetPointerStyle(0, &style) != 0) style = 0;
        }
        uint8_t resp[4] = {'C', 'S', (uint8_t)(style & 0xFF), (uint8_t)((style >> 8) & 0xFF)};
        return write_reply(fd, resp, sizeof(resp));
    }
    default:
        break;
    }
    return 0;
}

int main(int argc, char **argv) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    if (load_ohinput() != 0) {
        return 1;
    }

    if (argc == 4 && strcmp(argv[1], "--test") == 0) {
        int32_t x = atoi(argv[2]);
        int32_t y = atoi(argv[3]);
        int rc = inject_mouse(MOUSE_ACTION_MOVE, x, y, MOUSE_BUTTON_NONE, -1, 0.0f);
        printf("inject_mouse(%d, %d) rc=%d\n", x, y, rc);
        return rc == 0 ? 0 : 2;
    }

    char port_path[128];
    for (;;) {
        if (find_agent_port(port_path, sizeof(port_path)) != 0) {
            sleep(1);
            continue;
        }
        int fd = open(port_path, O_RDWR | O_NOCTTY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) {
            sleep(1);
            continue;
        }
        int connected = 0;
        for (;;) {
            HmosAgentPacket pkt;
            ssize_t r = read_full(fd, &pkt, sizeof(pkt));
            if (r != (ssize_t)sizeof(pkt) || pkt.magic != HMOS_AGENT_MAGIC) break;
            if (!connected) {
                connected = 1;
                fprintf(stderr, "hmos-input-agent: host connected on %s\n", port_path);
                keep_screen_awake();
            }
            if (handle_packet(fd, &pkt) != 0) break;
        }
        close(fd);
        if (connected) {
            reset_input();
            fprintf(stderr, "hmos-input-agent: host disconnected\n");
        }
        usleep(250000);
    }
    return 0;
}
