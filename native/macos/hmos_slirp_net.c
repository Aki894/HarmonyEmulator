// SPDX-License-Identifier: MIT
// Lightweight zero-root NAT networking daemon bridging QEMU's -netdev stream (Unix socket,
// 4-byte big-endian length-prefixed Ethernet frames) onto Homebrew libslirp.
// Provides DHCP (10.0.2.15/24), gateway (10.0.2.2), DNS (10.0.2.3), and optional hdc hostfwd.

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <slirp/libslirp.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MAX_TIMERS 64
#define MAX_POLL_FDS 512
#define MAX_FRAME_SIZE 65536
#define RX_BUF_SIZE (128 * 1024)
#define TX_BUF_SIZE (4 * 1024 * 1024)

typedef struct TimerSlot {
    bool used;
    bool armed;
    int64_t expire_ms;
    SlirpTimerCb cb;
    void *cb_opaque;
} TimerSlot;

typedef struct AppState {
    int listen_fd;
    int client_fd;
    const char *unix_path;
    Slirp *slirp;

    uint8_t rx_buf[RX_BUF_SIZE];
    size_t rx_len;

    uint8_t *tx_buf;
    size_t tx_off;
    size_t tx_len;

    TimerSlot timers[MAX_TIMERS];

    struct pollfd poll_fds[MAX_POLL_FDS];
    nfds_t poll_nfds;
} AppState;

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
}

static int64_t now_ms(void) {
    return now_ns() / 1000000LL;
}

static void set_nonblock(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) {
        fcntl(fd, F_SETFL, fl | O_NONBLOCK);
    }
}

static void flush_tx(AppState *st) {
    while (st->tx_len > 0 && st->client_fd >= 0) {
        ssize_t n = write(st->client_fd, st->tx_buf + st->tx_off, st->tx_len);
        if (n > 0) {
            st->tx_off += (size_t)n;
            st->tx_len -= (size_t)n;
            if (st->tx_len == 0) {
                st->tx_off = 0;
            }
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            fprintf(stderr, "hmos-slirp-net: tx write error: %s\n", strerror(errno));
            g_stop = 1;
            break;
        }
    }
}

static slirp_ssize_t cb_send_packet(const void *buf, size_t len, void *opaque) {
    AppState *st = (AppState *)opaque;
    if (len == 0 || len > MAX_FRAME_SIZE) {
        return -1;
    }
    size_t need = 4 + len;
    if (st->tx_off + st->tx_len + need > TX_BUF_SIZE) {
        if (st->tx_off > 0) {
            memmove(st->tx_buf, st->tx_buf + st->tx_off, st->tx_len);
            st->tx_off = 0;
        }
        if (st->tx_len + need > TX_BUF_SIZE) {
            // Per libslirp.h contract, drop instead of blocking.
            return (slirp_ssize_t)len;
        }
    }
    uint32_t be_len = htonl((uint32_t)len);
    size_t pos = st->tx_off + st->tx_len;
    memcpy(st->tx_buf + pos, &be_len, 4);
    memcpy(st->tx_buf + pos + 4, buf, len);
    st->tx_len += need;
    flush_tx(st);
    return (slirp_ssize_t)len;
}

static void cb_guest_error(const char *msg, void *opaque) {
    (void)opaque;
    fprintf(stderr, "hmos-slirp-net: guest error: %s\n", msg ? msg : "(null)");
    fflush(stderr);
}

static int64_t cb_clock_get_ns(void *opaque) {
    (void)opaque;
    return now_ns();
}

static void *cb_timer_new(SlirpTimerCb cb, void *cb_opaque, void *opaque) {
    AppState *st = (AppState *)opaque;
    for (int i = 0; i < MAX_TIMERS; ++i) {
        if (!st->timers[i].used) {
            st->timers[i].used = true;
            st->timers[i].armed = false;
            st->timers[i].expire_ms = 0;
            st->timers[i].cb = cb;
            st->timers[i].cb_opaque = cb_opaque;
            return &st->timers[i];
        }
    }
    fprintf(stderr, "hmos-slirp-net: WARN timer table full\n");
    return NULL;
}

static void cb_timer_free(void *timer, void *opaque) {
    (void)opaque;
    if (!timer) return;
    TimerSlot *t = (TimerSlot *)timer;
    t->used = false;
    t->armed = false;
    t->cb = NULL;
    t->cb_opaque = NULL;
}

static void cb_timer_mod(void *timer, int64_t expire_time, void *opaque) {
    (void)opaque;
    if (!timer) return;
    TimerSlot *t = (TimerSlot *)timer;
    if (!t->used) return;
    t->armed = true;
    t->expire_ms = expire_time;
}

static void cb_register_poll_socket(slirp_os_socket fd, void *opaque) {
    (void)fd;
    (void)opaque;
}

static void cb_unregister_poll_socket(slirp_os_socket fd, void *opaque) {
    (void)fd;
    (void)opaque;
}

static void cb_notify(void *opaque) {
    (void)opaque;
}

static int slirp_events_to_poll(int ev) {
    int p = 0;
    if (ev & SLIRP_POLL_IN) p |= POLLIN;
    if (ev & SLIRP_POLL_OUT) p |= POLLOUT;
    if (ev & SLIRP_POLL_PRI) p |= POLLPRI;
    if (ev & SLIRP_POLL_ERR) p |= POLLERR;
    if (ev & SLIRP_POLL_HUP) p |= POLLHUP;
    return p;
}

static int poll_events_to_slirp(short ev) {
    int s = 0;
    if (ev & POLLIN) s |= SLIRP_POLL_IN;
    if (ev & POLLOUT) s |= SLIRP_POLL_OUT;
    if (ev & POLLPRI) s |= SLIRP_POLL_PRI;
    if (ev & POLLERR) s |= SLIRP_POLL_ERR;
    if (ev & POLLHUP) s |= SLIRP_POLL_HUP;
    return s;
}

static int cb_add_poll_socket(slirp_os_socket fd, int events, void *opaque) {
    AppState *st = (AppState *)opaque;
    if (st->poll_nfds >= MAX_POLL_FDS) {
        return -1;
    }
    int idx = (int)st->poll_nfds;
    st->poll_fds[idx].fd = fd;
    st->poll_fds[idx].events = (short)slirp_events_to_poll(events);
    st->poll_fds[idx].revents = 0;
    st->poll_nfds++;
    return idx;
}

static int cb_get_revents(int idx, void *opaque) {
    AppState *st = (AppState *)opaque;
    if (idx < 0 || (nfds_t)idx >= st->poll_nfds) {
        return 0;
    }
    return poll_events_to_slirp(st->poll_fds[idx].revents);
}

static void fire_expired_timers(AppState *st) {
    int64_t tnow = now_ms();
    for (int i = 0; i < MAX_TIMERS; ++i) {
        TimerSlot *t = &st->timers[i];
        if (t->used && t->armed && t->expire_ms <= tnow) {
            t->armed = false;
            if (t->cb) {
                t->cb(t->cb_opaque);
            }
        }
    }
}

static uint32_t clamp_timeout_ms(AppState *st, uint32_t timeout_ms) {
    if (timeout_ms > 50) {
        timeout_ms = 50;
    }
    int64_t tnow = now_ms();
    for (int i = 0; i < MAX_TIMERS; ++i) {
        TimerSlot *t = &st->timers[i];
        if (t->used && t->armed) {
            int64_t rem = t->expire_ms - tnow;
            if (rem <= 0) return 0;
            if ((uint64_t)rem < timeout_ms) {
                timeout_ms = (uint32_t)rem;
            }
        }
    }
    return timeout_ms;
}

static bool handle_rx(AppState *st) {
    for (;;) {
        size_t avail = RX_BUF_SIZE - st->rx_len;
        if (avail == 0) {
            fprintf(stderr, "hmos-slirp-net: rx buffer overflow\n");
            return false;
        }
        ssize_t n = read(st->client_fd, st->rx_buf + st->rx_len, avail);
        if (n > 0) {
            st->rx_len += (size_t)n;
            while (st->rx_len >= 4) {
                uint32_t be_len = 0;
                memcpy(&be_len, st->rx_buf, 4);
                uint32_t frame_len = ntohl(be_len);
                if (frame_len == 0 || frame_len > MAX_FRAME_SIZE) {
                    fprintf(stderr, "hmos-slirp-net: invalid frame_len=%u\n", frame_len);
                    return false;
                }
                if (st->rx_len < 4 + (size_t)frame_len) {
                    break;
                }
                slirp_input(st->slirp, st->rx_buf + 4, (int)frame_len);
                size_t consumed = 4 + (size_t)frame_len;
                st->rx_len -= consumed;
                if (st->rx_len > 0) {
                    memmove(st->rx_buf, st->rx_buf + consumed, st->rx_len);
                }
            }
        } else if (n == 0) {
            fprintf(stderr, "hmos-slirp-net: client EOF\n");
            return false;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return true;
        } else if (errno == EINTR) {
            continue;
        } else {
            fprintf(stderr, "hmos-slirp-net: rx read error: %s\n", strerror(errno));
            return false;
        }
    }
}

static int make_listen_socket(const char *path) {
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) {
        fprintf(stderr, "hmos-slirp-net: socket() failed: %s\n", strerror(errno));
        return -1;
    }
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (strlen(path) >= sizeof(addr.sun_path)) {
        fprintf(stderr, "hmos-slirp-net: unix path too long: %s\n", path);
        close(fd);
        return -1;
    }
    strncpy(addr.sun_path, path, sizeof(addr.sun_path) - 1);
    unlink(path);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        fprintf(stderr, "hmos-slirp-net: bind(%s) failed: %s\n", path, strerror(errno));
        close(fd);
        return -1;
    }
    if (listen(fd, 1) != 0) {
        fprintf(stderr, "hmos-slirp-net: listen(%s) failed: %s\n", path, strerror(errno));
        unlink(path);
        close(fd);
        return -1;
    }
    return fd;
}

static void usage(const char *prog) {
    fprintf(stderr, "Usage: %s --unix <path> [--hdc-port <port>] [--exit-on-eof]\n", prog);
}

int main(int argc, char **argv) {
    const char *unix_path = NULL;
    int hdc_port = 0;
    bool exit_on_eof = false;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--unix") == 0 && i + 1 < argc) {
            unix_path = argv[++i];
        } else if (strcmp(argv[i], "--hdc-port") == 0 && i + 1 < argc) {
            hdc_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--exit-on-eof") == 0) {
            exit_on_eof = true;
        } else {
            usage(argv[0]);
            return 2;
        }
    }
    if (!unix_path) {
        usage(argv[0]);
        return 2;
    }

    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    AppState st;
    memset(&st, 0, sizeof(st));
    st.listen_fd = -1;
    st.client_fd = -1;
    st.unix_path = unix_path;
    st.tx_buf = (uint8_t *)malloc(TX_BUF_SIZE);
    if (!st.tx_buf) {
        fprintf(stderr, "hmos-slirp-net: out of memory\n");
        return 1;
    }

    st.listen_fd = make_listen_socket(unix_path);
    if (st.listen_fd < 0) {
        free(st.tx_buf);
        return 1;
    }

    SlirpCb cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.send_packet = cb_send_packet;
    cbs.guest_error = cb_guest_error;
    cbs.clock_get_ns = cb_clock_get_ns;
    cbs.timer_new = cb_timer_new;
    cbs.timer_free = cb_timer_free;
    cbs.timer_mod = cb_timer_mod;
    cbs.register_poll_socket = cb_register_poll_socket;
    cbs.unregister_poll_socket = cb_unregister_poll_socket;
    cbs.notify = cb_notify;

    SlirpConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    cfg.version = 6;
    cfg.restricted = 0;
    cfg.in_enabled = true;
    inet_pton(AF_INET, "10.0.2.0", &cfg.vnetwork);
    inet_pton(AF_INET, "255.255.255.0", &cfg.vnetmask);
    inet_pton(AF_INET, "10.0.2.2", &cfg.vhost);
    cfg.in6_enabled = false;
    inet_pton(AF_INET, "10.0.2.15", &cfg.vdhcp_start);
    inet_pton(AF_INET, "10.0.2.3", &cfg.vnameserver);
    cfg.vhostname = "hmos-pc";
    cfg.if_mtu = 1500;
    cfg.if_mru = 1500;
    cfg.disable_host_loopback = false;

    st.slirp = slirp_new(&cfg, &cbs, &st);
    if (!st.slirp) {
        fprintf(stderr, "hmos-slirp-net: slirp_new failed\n");
        close(st.listen_fd);
        unlink(unix_path);
        free(st.tx_buf);
        return 1;
    }

    if (hdc_port > 0) {
        struct in_addr haddr, gaddr;
        haddr.s_addr = inet_addr("127.0.0.1");
        gaddr.s_addr = inet_addr("10.0.2.15");
        int rc = slirp_add_hostfwd(st.slirp, 0, haddr, hdc_port, gaddr, 5555);
        fprintf(stderr, "hmos-slirp-net: hostfwd tcp:127.0.0.1:%d -> 10.0.2.15:5555 rc=%d\n",
                hdc_port, rc);
    }
    fprintf(stderr, "hmos-slirp-net: listening on %s\n", unix_path);
    fflush(stderr);

    while (!g_stop) {
        int cfd = accept(st.listen_fd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "hmos-slirp-net: accept error: %s\n", strerror(errno));
            break;
        }
        set_nonblock(cfd);
        st.client_fd = cfd;
        st.rx_len = 0;
        st.tx_off = 0;
        st.tx_len = 0;
        fprintf(stderr, "hmos-slirp-net: QEMU client connected\n");
        fflush(stderr);

        while (!g_stop) {
            st.poll_nfds = 0;
            st.poll_fds[0].fd = st.client_fd;
            st.poll_fds[0].events = (short)(POLLIN | (st.tx_len > 0 ? POLLOUT : 0));
            st.poll_fds[0].revents = 0;
            st.poll_nfds = 1;

            uint32_t timeout_ms = 50;
            slirp_pollfds_fill_socket(st.slirp, &timeout_ms, cb_add_poll_socket, &st);
            timeout_ms = clamp_timeout_ms(&st, timeout_ms);

            int prc = poll(st.poll_fds, st.poll_nfds, (int)timeout_ms);
            if (prc < 0 && errno == EINTR) {
                continue;
            }
            slirp_pollfds_poll(st.slirp, prc < 0, cb_get_revents, &st);
            fire_expired_timers(&st);

            short crev = st.poll_fds[0].revents;
            if (crev & POLLOUT) {
                flush_tx(&st);
            }
            if (crev & (POLLIN | POLLHUP | POLLERR)) {
                if (!handle_rx(&st)) {
                    break;
                }
            }
        }

        close(st.client_fd);
        st.client_fd = -1;
        if (exit_on_eof) {
            break;
        }
    }

    slirp_cleanup(st.slirp);
    if (st.listen_fd >= 0) close(st.listen_fd);
    unlink(unix_path);
    free(st.tx_buf);
    fprintf(stderr, "hmos-slirp-net: exited cleanly\n");
    return 0;
}
