/* host_discord_rpc.c -- Non-blocking Discord Rich Presence over unix IPC. */
#ifdef ISAAC_NATIVE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

/* Official Discord Game Database ID for "The Binding of Isaac: Repentance". */
#define DISCORD_ISAAC_CLIENT_ID "1440541073335386244"

enum {
    RPC_OP_HANDSHAKE = 0,
    RPC_OP_FRAME     = 1,
    RPC_OP_CLOSE     = 2,
    RPC_OP_PING      = 3,
    RPC_OP_PONG      = 4,
};

enum {
    RPC_DISCONNECTED = 0,
    RPC_CONNECTING,
    RPC_HANDSHAKE_SENT,
    RPC_ACTIVE,
};

static int     g_rpc_fd = -1;
static int     g_rpc_state = RPC_DISCONNECTED;
static int64_t g_start_ts = 0;
static time_t  g_last_retry = 0;
static time_t  g_last_poll = 0;
static int     g_nonce_seq = 0;
static uint8_t g_rx_buf[4096];
static size_t  g_rx_len = 0;

static void rpc_disconnect(void) {
    if (g_rpc_fd >= 0) {
        close(g_rpc_fd);
        g_rpc_fd = -1;
    }
    g_rpc_state = RPC_DISCONNECTED;
    g_rx_len = 0;
}

static int rpc_send_frame(uint32_t op, const char *json) {
    if (g_rpc_fd < 0) return -1;
    uint32_t len = json ? (uint32_t)strlen(json) : 0u;
    uint8_t pkt[1024];
    if (8u + len > sizeof pkt) return -1;
    memcpy(pkt + 0, &op, 4);
    memcpy(pkt + 4, &len, 4);
    if (len) memcpy(pkt + 8, json, len);
    ssize_t wr = send(g_rpc_fd, pkt, 8u + len, 0);
    if (wr != (ssize_t)(8u + len)) return -1;
    return 0;
}

static void rpc_send_activity(int clear) {
    char payload[512];
    int pid = (int)getpid();
    int seq = ++g_nonce_seq;
    if (clear) {
        snprintf(payload, sizeof payload,
                 "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%d},\"nonce\":\"isaac-%d\"}",
                 pid, seq);
    } else {
        snprintf(payload, sizeof payload,
                 "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":%d,\"activity\":{"
                 "\"details\":\"Repentance+\","
                 "\"timestamps\":{\"start\":%lld}"
                 "}},\"nonce\":\"isaac-%d\"}",
                 pid, (long long)g_start_ts, seq);
    }
    if (rpc_send_frame(RPC_OP_FRAME, payload) != 0) rpc_disconnect();
}

static void rpc_send_handshake(void) {
    char payload[128];
    snprintf(payload, sizeof payload,
             "{\"v\":1,\"client_id\":\"%s\"}", DISCORD_ISAAC_CLIENT_ID);
    if (rpc_send_frame(RPC_OP_HANDSHAKE, payload) == 0) {
        g_rpc_state = RPC_HANDSHAKE_SENT;
    } else {
        rpc_disconnect();
    }
}

static int try_connect_dir(const char *dir) {
    if (!dir || !dir[0]) return 0;
    size_t dlen = strlen(dir);
    while (dlen > 1 && dir[dlen - 1] == '/') --dlen;

    for (int idx = 0; idx < 10; ++idx) {
        struct sockaddr_un sa;
        memset(&sa, 0, sizeof sa);
        sa.sun_family = AF_UNIX;
        int n = snprintf(sa.sun_path, sizeof sa.sun_path, "%.*s/discord-ipc-%d",
                         (int)dlen, dir, idx);
        if (n <= 0 || (size_t)n >= sizeof sa.sun_path) continue;

        int fd = socket(AF_UNIX, SOCK_STREAM, 0);
        if (fd < 0) continue;

        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        int fl = fcntl(fd, F_GETFL, 0);
        if (fl >= 0) fcntl(fd, F_SETFL, fl | O_NONBLOCK);

        if (connect(fd, (struct sockaddr *)&sa, sizeof sa) == 0) {
            g_rpc_fd = fd;
            rpc_send_handshake();
            return (g_rpc_fd >= 0) ? 1 : -1;
        }
        if (errno == EINPROGRESS) {
            g_rpc_fd = fd;
            g_rpc_state = RPC_CONNECTING;
            return 1;
        }
        close(fd);
    }
    return 0;
}

static void rpc_try_connect(void) {
    char darwin_tmp[512];
    darwin_tmp[0] = '\0';
    confstr(_CS_DARWIN_USER_TEMP_DIR, darwin_tmp, sizeof darwin_tmp);
    const char *dirs[] = {
        getenv("XDG_RUNTIME_DIR"),
        getenv("TMPDIR"),
        darwin_tmp[0] ? darwin_tmp : NULL,
        getenv("TMP"),
        getenv("TEMP"),
        "/tmp",
    };
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; ++i) {
        int rc = try_connect_dir(dirs[i]);
        if (rc != 0) return;
    }
}

static void rpc_drain_rx(void) {
    while (g_rpc_fd >= 0) {
        if (g_rx_len >= sizeof g_rx_buf) { rpc_disconnect(); return; }
        ssize_t n = recv(g_rpc_fd, g_rx_buf + g_rx_len, sizeof g_rx_buf - g_rx_len, 0);
        if (n > 0) {
            g_rx_len += (size_t)n;
        } else if (n == 0) {
            rpc_disconnect();
            return;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            rpc_disconnect();
            return;
        }
    }

    while (g_rx_len >= 8u && g_rpc_fd >= 0) {
        uint32_t op = 0, plen = 0;
        memcpy(&op, g_rx_buf + 0, 4);
        memcpy(&plen, g_rx_buf + 4, 4);
        if (plen > sizeof g_rx_buf - 8u) { rpc_disconnect(); return; }
        if (g_rx_len < 8u + plen) break;

        char msg[4096];
        memcpy(msg, g_rx_buf + 8, plen);
        msg[plen] = '\0';

        size_t total = 8u + plen;
        if (g_rx_len > total) memmove(g_rx_buf, g_rx_buf + total, g_rx_len - total);
        g_rx_len -= total;

        if (op == RPC_OP_CLOSE) {
            rpc_disconnect();
            return;
        } else if (op == RPC_OP_PING) {
            if (rpc_send_frame(RPC_OP_PONG, msg) != 0) { rpc_disconnect(); return; }
        } else if (op == RPC_OP_FRAME && g_rpc_state == RPC_HANDSHAKE_SENT) {
            if (strstr(msg, "\"READY\"")) {
                g_rpc_state = RPC_ACTIVE;
                rpc_send_activity(0);
            } else if (strstr(msg, "\"ERROR\"")) {
                rpc_disconnect();
                return;
            }
        }
    }
}

void isaac_discord_init(void) {
    if (!g_start_ts) g_start_ts = (int64_t)time(NULL);
}

void isaac_discord_poll(int enabled) {
    if (!enabled) {
        if (g_rpc_state == RPC_ACTIVE) rpc_send_activity(1);
        rpc_disconnect();
        return;
    }
    time_t now = time(NULL);
    if (now == g_last_poll) return;
    g_last_poll = now;

    if (!g_start_ts) g_start_ts = (int64_t)now;

    if (g_rpc_state == RPC_DISCONNECTED) {
        if (now - g_last_retry < 5) return;
        g_last_retry = now;
        rpc_try_connect();
        return;
    }

    if (g_rpc_state == RPC_CONNECTING) {
        struct pollfd pfd = { .fd = g_rpc_fd, .events = POLLOUT };
        if (poll(&pfd, 1, 0) > 0) {
            int err = 0;
            socklen_t elen = sizeof err;
            if (getsockopt(g_rpc_fd, SOL_SOCKET, SO_ERROR, &err, &elen) == 0 && err == 0) {
                rpc_send_handshake();
            } else {
                rpc_disconnect();
            }
        }
        return;
    }

    rpc_drain_rx();
}

void isaac_discord_shutdown(void) {
    if (g_rpc_state == RPC_ACTIVE) {
        rpc_send_activity(1);
        rpc_send_frame(RPC_OP_CLOSE, "{}");
    }
    rpc_disconnect();
}

#endif /* ISAAC_NATIVE */
