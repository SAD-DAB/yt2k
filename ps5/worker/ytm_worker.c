/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Minimal loopback-only SceShellUI audio sink worker (Phase 4).
 *
 * - Pure freestanding C: zero libc, zero Mono, zero UI hooks, zero file I/O.
 * - Connects strictly to 127.0.0.1:<ipc_port> with the per-run random key
 *   patched into g_worker_cfg in memory prior to injection.
 * - Holds a 200 ms stereo ring buffer (9600 frames) with Q16 linear-interp
 *   drift resampling driven by daemon W_RATE commands (clamped to +/-1%).
 * - Opens AudioOut MAIN (user=0xff, type=0, grain=256, rate=48000, param=1)
 *   only when playing; cleanly closes AudioOut and exits pthread on W_QUIT
 *   or daemon disconnect (no zombie threads, no open audio handles).
 */

#include "../protocol/ytm_proto.h"
#include <stddef.h>
#include <stdint.h>

/* FreeBSD PS5 constants verified against ps5-payload-sdk target/include */
#define W_AF_INET       2
#define W_SOCK_STREAM   1
#define W_IPPROTO_TCP   6
#define W_TCP_NODELAY   1
#define W_SOL_SOCKET    0xffff
#define W_SO_NOSIGPIPE  0x0800
#define W_SO_ERROR      0x1007
#define W_SO_NBIO       0x1200
#define W_MSG_DONTWAIT  0x80
#define W_F_GETFL       3
#define W_F_SETFL       4
#define W_O_NONBLOCK    0x0004
#define W_EINTR         4
#define W_EAGAIN        35
#define W_EWOULDBLOCK   35
#define W_EINPROGRESS   36
#define W_POLLIN        0x0001
#define W_POLLOUT       0x0004
#define W_POLLERR       0x0008
#define W_POLLHUP       0x0010
#define W_POLLNVAL      0x0020

struct w_in_addr {
    uint32_t s_addr;
};

struct w_sockaddr_in {
    uint8_t  sin_len;
    uint8_t  sin_family;
    uint16_t sin_port;
    struct w_in_addr sin_addr;
    char     sin_zero[8];
};

struct w_pollfd {
    int   fd;
    short events;
    short revents;
};

typedef int (*w_audio_init_t)(void);
typedef int (*w_audio_open_t)(int, int, int, unsigned, unsigned, unsigned);
typedef int (*w_audio_output_t)(int, const void *);
typedef int (*w_audio_close_t)(int);

typedef int (*w_socket_t)(int, int, int);
typedef int (*w_connect_t)(int, const void *, uint32_t);
typedef long (*w_send_t)(int, const void *, size_t, int);
typedef long (*w_recv_t)(int, void *, size_t, int);
typedef int (*w_poll_t)(struct w_pollfd *, unsigned, int);
typedef int (*w_setsockopt_t)(int, int, int, const void *, uint32_t);
typedef int (*w_getsockopt_t)(int, int, int, void *, uint32_t *);
typedef int (*w_fcntl_t)(int, int, ...);
typedef int (*w_close_t)(int);
typedef int *(*w_error_t)(void);
typedef int (*w_usleep_t)(unsigned);

__attribute__((used, section(".data")))
volatile struct YtmWorkerConfig g_worker_cfg = {
    YTM_WORKER_CFG_MAGIC,
    1u,
    0u,
    0u,
    {0},
    0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
};

struct WorkerState {
    w_audio_init_t   fn_init;
    w_audio_open_t   fn_open;
    w_audio_output_t fn_output;
    w_audio_close_t  fn_close_out;

    w_socket_t     fn_socket;
    w_connect_t    fn_connect;
    w_send_t       fn_send;
    w_recv_t       fn_recv;
    w_poll_t       fn_poll;
    w_setsockopt_t fn_setsockopt;
    w_getsockopt_t fn_getsockopt;
    w_fcntl_t      fn_fcntl;
    w_close_t      fn_close;
    w_error_t      fn_error;
    w_usleep_t     fn_usleep;

    int fd;
    int out;
    int audio_state; /* 0=closed, 1=open, 2=error */
    int want_play;
    int quit;

    int last_audio_rc;
    uint32_t audio_errors;
    uint32_t grains;
    uint32_t underruns;
    uint32_t overflows;

    /* 200 ms stereo ring buffer + Q16 drift state */
    uint32_t head;
    uint32_t count;
    uint32_t phase_q16;
    uint32_t step_q16;
    int      primed;
    int16_t  last_l;
    int16_t  last_r;
    uint32_t fade_in_rem;

    /* TX queue (bounded) */
    uint8_t  tx[2048];
    uint32_t tx_len;

    struct ytm_parser parser;
    int16_t ring[YTM_WORKER_CAP_FRAMES * 2u];
    int16_t grain_out[YTM_AUDIO_GRAIN * 2u];
};

static struct WorkerState g_ws;

static int get_err(struct WorkerState *s) {
    return s->fn_error ? *s->fn_error() : 0;
}

static void ring_clear(struct WorkerState *s) {
    s->head = 0;
    s->count = 0;
    s->phase_q16 = 0;
    s->step_q16 = 65536u;
    s->primed = 0;
    s->last_l = 0;
    s->last_r = 0;
    s->fade_in_rem = 96u;
}

static void ring_push(struct WorkerState *s, const uint8_t *bytes, uint32_t n) {
    uint32_t frames = n / 4u;
    for (uint32_t i = 0; i < frames; ++i) {
        if (s->count >= YTM_WORKER_CAP_FRAMES) {
            s->head = (s->head + 1u) % YTM_WORKER_CAP_FRAMES;
            --s->count;
            ++s->overflows;
        }
        uint32_t at = (s->head + s->count) % YTM_WORKER_CAP_FRAMES;
        int16_t l = (int16_t)((uint16_t)bytes[i * 4u] | ((uint16_t)bytes[i * 4u + 1u] << 8));
        int16_t r = (int16_t)((uint16_t)bytes[i * 4u + 2u] | ((uint16_t)bytes[i * 4u + 3u] << 8));
        s->ring[at * 2u] = l;
        s->ring[at * 2u + 1u] = r;
        ++s->count;
    }
}

static void ring_render(struct WorkerState *s, int16_t *out) {
    if (!s->primed) {
        if (s->count < YTM_WORKER_PRIME_FRAMES) {
            for (unsigned i = 0; i < YTM_AUDIO_GRAIN * 2u; ++i) {
                out[i] = 0;
            }
            return;
        }
        s->primed = 1;
        s->fade_in_rem = 96u;
    }

    uint32_t step = s->step_q16;
    if (step < 64880u) step = 64880u;
    if (step > 66191u) step = 66191u;

    int underrun = 0;
    for (unsigned i = 0; i < YTM_AUDIO_GRAIN; ++i) {
        if (s->count == 0u) {
            out[i * 2u] = 0;
            out[i * 2u + 1u] = 0;
            underrun = 1;
            continue;
        }
        uint32_t next = (s->head + 1u) % YTM_WORKER_CAP_FRAMES;
        int32_t al = s->ring[s->head * 2u];
        int32_t ar = s->ring[s->head * 2u + 1u];
        int32_t bl = (s->count > 1u) ? s->ring[next * 2u] : al;
        int32_t br = (s->count > 1u) ? s->ring[next * 2u + 1u] : ar;
        int16_t l = (int16_t)(al + (((bl - al) * (int32_t)s->phase_q16) >> 16));
        int16_t r = (int16_t)(ar + (((br - ar) * (int32_t)s->phase_q16) >> 16));

        if (s->fade_in_rem > 0u) {
            int32_t gain = (int32_t)(96u - s->fade_in_rem + 1u);
            l = (int16_t)(((int32_t)l * gain) / 96);
            r = (int16_t)(((int32_t)r * gain) / 96);
            --s->fade_in_rem;
        }
        out[i * 2u] = l;
        out[i * 2u + 1u] = r;
        s->last_l = l;
        s->last_r = r;

        s->phase_q16 += step;
        uint32_t take = s->phase_q16 >> 16;
        s->phase_q16 &= 0xffffu;
        if (take > s->count) take = s->count;
        s->head = (s->head + take) % YTM_WORKER_CAP_FRAMES;
        s->count -= take;
        if (s->count == 0u) {
            s->phase_q16 = 0;
            s->primed = 0;
            underrun = 1;
        }
    }
    if (underrun) {
        ++s->underruns;
    }
}

static int tx_flush(struct WorkerState *s) {
    while (s->tx_len > 0u) {
        long n = s->fn_send(s->fd, s->tx, s->tx_len, W_MSG_DONTWAIT);
        if (n < 0) {
            int e = get_err(s);
            if (e == W_EINTR) continue;
            if (e == W_EAGAIN || e == W_EWOULDBLOCK) return 1;
            return 0;
        }
        if (n == 0) return 0;
        uint32_t sent = (uint32_t)n;
        uint32_t rem = s->tx_len - sent;
        for (uint32_t i = 0; i < rem; ++i) {
            s->tx[i] = s->tx[sent + i];
        }
        s->tx_len = rem;
    }
    return 1;
}

static int tx_send(struct WorkerState *s, uint8_t type, uint16_t flags,
                   const uint8_t *payload, uint32_t plen) {
    if (s->tx_len + YTM_HEADER_SIZE + plen > sizeof(s->tx)) {
        if (!tx_flush(s)) return 0;
        if (s->tx_len + YTM_HEADER_SIZE + plen > sizeof(s->tx)) {
            return 1; /* drop non-critical telemetry if loopback briefly full */
        }
    }
    ytm_put_header(s->tx + s->tx_len, type, flags, plen);
    for (uint32_t i = 0; i < plen; ++i) {
        s->tx[s->tx_len + YTM_HEADER_SIZE + i] = payload[i];
    }
    s->tx_len += YTM_HEADER_SIZE + plen;
    return tx_flush(s);
}

static int send_status(struct WorkerState *s) {
    uint8_t p[32];
    ytm_put_u32(p + 0,  (uint32_t)s->audio_state);
    ytm_put_u32(p + 4,  s->count);
    ytm_put_u32(p + 8,  s->underruns);
    ytm_put_u32(p + 12, s->overflows);
    ytm_put_u32(p + 16, s->step_q16);
    ytm_put_u32(p + 20, (uint32_t)s->last_audio_rc);
    ytm_put_u32(p + 24, s->audio_errors);
    ytm_put_u32(p + 28, s->grains);
    return tx_send(s, YTM_WMSG_STATUS, 0u, p, sizeof(p));
}

static void close_audio(struct WorkerState *s) {
    if (s->out >= 0) {
        (void)s->fn_output(s->out, NULL);
        (void)s->fn_close_out(s->out);
        s->out = -1;
    }
    s->audio_state = 0;
    ring_clear(s);
}

static int open_audio(struct WorkerState *s) {
    if (s->out >= 0) return 1;
    int irc = s->fn_init();
    s->last_audio_rc = irc;
    int h = s->fn_open(0xff, 0, 0, YTM_AUDIO_GRAIN, YTM_SAMPLE_RATE, 1u);
    s->last_audio_rc = h;
    if (h < 0) {
        s->audio_state = 3; /* error */
        ++s->audio_errors;
        return 0;
    }
    s->out = h;
    s->audio_state = 2; /* playing/open */
    return 1;
}

static int on_frame(void *ctx, uint8_t type, uint16_t flags,
                    const uint8_t *payload, uint32_t len) {
    struct WorkerState *s = (struct WorkerState *)ctx;
    if (type == YTM_WMSG_PCM) {
        if ((len & 3u) != 0u) return 0;
        if (s->want_play) {
            ring_push(s, payload, len);
        }
    } else if (type == YTM_WMSG_RATE) {
        if (len != 4u) return 0;
        uint32_t r = ytm_get_u32(payload);
        if (r < 64880u) r = 64880u;
        if (r > 66191u) r = 66191u;
        s->step_q16 = r;
    } else if (type == YTM_WMSG_PLAY) {
        int want = (flags & YTM_PLAY_ENABLE) ? 1 : 0;
        s->want_play = want;
        if (want) {
            (void)open_audio(s);
        } else {
            close_audio(s);
        }
        (void)send_status(s);
    } else if (type == YTM_WMSG_RESET) {
        ring_clear(s);
        (void)send_status(s);
    } else if (type == YTM_WMSG_QUIT) {
        s->want_play = 0;
        s->quit = 1;
    } else if (type == YTM_WMSG_PING) {
        (void)send_status(s);
    }
    return 1;
}

static int set_nonblocking(struct WorkerState *s, int fd) {
    if (s->fn_fcntl) {
        int fl = s->fn_fcntl(fd, W_F_GETFL, 0);
        if (fl >= 0 && s->fn_fcntl(fd, W_F_SETFL, fl | W_O_NONBLOCK) == 0) {
            return 1;
        }
    }
    int one = 1;
    return s->fn_setsockopt(fd, W_SOL_SOCKET, W_SO_NBIO, &one, sizeof(one)) == 0;
}

static int connect_loopback(struct WorkerState *s, uint16_t port, const uint8_t key[YTM_TOKEN_SIZE]) {
    int fd = s->fn_socket(W_AF_INET, W_SOCK_STREAM, 0);
    if (fd < 0) return -1;

    int one = 1;
    (void)s->fn_setsockopt(fd, W_SOL_SOCKET, W_SO_NOSIGPIPE, &one, sizeof(one));
    (void)s->fn_setsockopt(fd, W_IPPROTO_TCP, W_TCP_NODELAY, &one, sizeof(one));
    (void)set_nonblocking(s, fd);

    struct w_sockaddr_in addr;
    for (unsigned i = 0; i < sizeof(addr); ++i) {
        ((uint8_t *)&addr)[i] = 0;
    }
    addr.sin_len = (uint8_t)sizeof(addr);
    addr.sin_family = W_AF_INET;
    addr.sin_port = (uint16_t)(((port >> 8) & 0xffu) | ((port & 0xffu) << 8));
    addr.sin_addr.s_addr = 0x0100007fu; /* 127.0.0.1 in network byte order */

    int rc = s->fn_connect(fd, &addr, (uint32_t)sizeof(addr));
    if (rc != 0) {
        int e = get_err(s);
        if (e != W_EINPROGRESS && e != W_EINTR) {
            s->fn_close(fd);
            return -1;
        }
        int connected = 0;
        for (unsigned tries = 0; tries < 100u; ++tries) {
            struct w_pollfd pfd = { fd, W_POLLOUT, 0 };
            int ready = s->fn_poll(&pfd, 1u, 30);
            if (ready < 0) {
                if (get_err(s) == W_EINTR) continue;
                break;
            }
            if (ready == 0) continue;
            if (pfd.revents & (W_POLLERR | W_POLLHUP | W_POLLNVAL)) break;
            if (pfd.revents & W_POLLOUT) {
                int so_err = 0;
                uint32_t so_len = (uint32_t)sizeof(so_err);
                if (s->fn_getsockopt(fd, W_SOL_SOCKET, W_SO_ERROR, &so_err, &so_len) == 0 && so_err == 0) {
                    connected = 1;
                }
                break;
            }
        }
        if (!connected) {
            s->fn_close(fd);
            return -1;
        }
    }

    s->fd = fd;
    s->tx_len = 0;
    ytm_parser_reset(&s->parser);

    /* Send W_HELLO (u32 version=1, u8 key[32]). */
    uint8_t hello[4 + YTM_TOKEN_SIZE];
    ytm_put_u32(hello, YTM_PROTO_VERSION);
    for (unsigned i = 0; i < YTM_TOKEN_SIZE; ++i) {
        hello[4 + i] = key[i];
    }
    if (!tx_send(s, YTM_WMSG_HELLO, 0u, hello, sizeof(hello))) {
        s->fn_close(fd);
        s->fd = -1;
        return -1;
    }

    /* Wait for W_ACK (12 bytes total: 8B header + 4B status). */
    uint8_t ack[YTM_HEADER_SIZE + 4u];
    unsigned have = 0u;
    for (unsigned tries = 0; tries < 100u && have < sizeof(ack); ++tries) {
        (void)tx_flush(s);
        long n = s->fn_recv(fd, ack + have, sizeof(ack) - have, W_MSG_DONTWAIT);
        if (n > 0) {
            have += (unsigned)n;
            continue;
        }
        if (n == 0) break;
        int e = get_err(s);
        if (e != W_EAGAIN && e != W_EWOULDBLOCK && e != W_EINTR) break;
        struct w_pollfd pfd = { fd, (short)(W_POLLIN | (s->tx_len ? W_POLLOUT : 0)), 0 };
        (void)s->fn_poll(&pfd, 1u, 30);
    }
    if (have != sizeof(ack) || ack[0] != YTM_PROTO_MAGIC ||
        ack[1] != YTM_WMSG_ACK || ytm_get_u32(ack + 4) != 4u ||
        ytm_get_u32(ack + 8) != 0u) {
        s->fn_close(fd);
        s->fd = -1;
        return -1;
    }
    return fd;
}

static int read_incoming(struct WorkerState *s) {
    uint8_t buf[4096];
    for (unsigned budget = 0; budget < 16u; ++budget) {
        long n = s->fn_recv(s->fd, buf, sizeof(buf), W_MSG_DONTWAIT);
        if (n > 0) {
            if (!ytm_parser_feed(&s->parser, buf, (size_t)n, on_frame, s)) {
                return 0;
            }
            if (s->quit) return 1;
            continue;
        }
        if (n == 0) return 0;
        int e = get_err(s);
        if (e == W_EINTR) continue;
        if (e == W_EAGAIN || e == W_EWOULDBLOCK) return 1;
        return 0;
    }
    return 1;
}

void *worker_main(void *arg) {
    (void)arg;
    volatile struct YtmWorkerConfig *cfg = &g_worker_cfg;
    struct WorkerState *s = &g_ws;

    for (size_t i = 0; i < sizeof(*s); ++i) {
        ((uint8_t *)s)[i] = 0;
    }
    s->fd = -1;
    s->out = -1;
    s->step_q16 = 65536u;
    s->fade_in_rem = 96u;

    s->fn_init       = (w_audio_init_t)(uintptr_t)cfg->fn_audio_out_init;
    s->fn_open       = (w_audio_open_t)(uintptr_t)cfg->fn_audio_out_open;
    s->fn_output     = (w_audio_output_t)(uintptr_t)cfg->fn_audio_out_output;
    s->fn_close_out  = (w_audio_close_t)(uintptr_t)cfg->fn_audio_out_close;
    s->fn_socket     = (w_socket_t)(uintptr_t)cfg->fn_socket;
    s->fn_connect    = (w_connect_t)(uintptr_t)cfg->fn_connect;
    s->fn_send       = (w_send_t)(uintptr_t)cfg->fn_send;
    s->fn_recv       = (w_recv_t)(uintptr_t)cfg->fn_recv;
    s->fn_poll       = (w_poll_t)(uintptr_t)cfg->fn_poll;
    s->fn_setsockopt = (w_setsockopt_t)(uintptr_t)cfg->fn_setsockopt;
    s->fn_getsockopt = (w_getsockopt_t)(uintptr_t)cfg->fn_getsockopt;
    s->fn_fcntl      = (w_fcntl_t)(uintptr_t)cfg->fn_fcntl;
    s->fn_close      = (w_close_t)(uintptr_t)cfg->fn_close;
    s->fn_error      = (w_error_t)(uintptr_t)cfg->fn_error;
    s->fn_usleep     = (w_usleep_t)(uintptr_t)cfg->fn_usleep;

    if (!s->fn_init || !s->fn_open || !s->fn_output || !s->fn_close_out ||
        !s->fn_socket || !s->fn_connect || !s->fn_send || !s->fn_recv ||
        !s->fn_poll || !s->fn_setsockopt || !s->fn_getsockopt || !s->fn_close) {
        return NULL;
    }

    uint16_t port = cfg->ipc_port;
    uint8_t key[YTM_TOKEN_SIZE];
    for (unsigned i = 0; i < YTM_TOKEN_SIZE; ++i) {
        key[i] = cfg->ipc_key[i];
    }

    if (connect_loopback(s, port, key) < 0) {
        return NULL;
    }
    (void)send_status(s);

    uint32_t idle_ticks = 0u;
    uint32_t play_ticks = 0u;

    while (!s->quit) {
        if (!read_incoming(s) || !tx_flush(s)) {
            break;
        }
        if (s->quit) break;

        if (s->out >= 0) {
            ring_render(s, s->grain_out);
            int rc = s->fn_output(s->out, s->grain_out);
            ++s->grains;
            ++play_ticks;
            if (rc < 0) {
                s->last_audio_rc = rc;
                ++s->audio_errors;
                s->audio_state = 3;
                (void)send_status(s);
                if (s->audio_errors >= 20u) {
                    close_audio(s);
                    break;
                }
                if (s->fn_usleep) (void)s->fn_usleep(5000u);
            }
            /* Send flow-control status every 10 grains (~53 ms). */
            if (play_ticks >= 10u) {
                play_ticks = 0u;
                if (!send_status(s)) break;
            }
        } else {
            struct w_pollfd pfd = { s->fd, (short)(W_POLLIN | (s->tx_len ? W_POLLOUT : 0)), 0 };
            int ready = s->fn_poll(&pfd, 1u, 50);
            if (ready < 0 && get_err(s) != W_EINTR) {
                break;
            }
            if (ready > 0 && (pfd.revents & (W_POLLERR | W_POLLHUP | W_POLLNVAL))) {
                break;
            }
            ++idle_ticks;
            if (idle_ticks >= 10u) { /* ~500 ms idle heartbeat */
                idle_ticks = 0u;
                if (!send_status(s)) break;
            }
        }
    }

    close_audio(s);
    if (s->fd >= 0) {
        s->fn_close(s->fd);
        s->fd = -1;
    }
    return NULL;
}
