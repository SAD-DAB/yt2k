/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Shared wire protocol & binary patch configs for ytm-stream (Phase 4).
 * Compatible with freestanding C, C11, and C++17 (little-endian x86_64).
 */
#pragma once

#include <stddef.h>
#include <stdint.h>

#define YTM_PROTO_MAGIC       ((uint8_t)'Y')
#define YTM_PROTO_VERSION     1u
#define YTM_HEADER_SIZE       8u
#define YTM_MAX_PAYLOAD       16384u
#define YTM_TOKEN_SIZE        32u
#define YTM_SAMPLE_RATE       48000u
#define YTM_CHANNELS          2u
#define YTM_FMT_S16LE         1u
#define YTM_BYTES_PER_FRAME   4u
#define YTM_AUDIO_GRAIN       256u
#define YTM_DEFAULT_PORT      9246u
#define YTM_DEFAULT_WEB_PORT  9248u

#define YTM_DAEMON_CFG_MAGIC  0x59544D4441454D32ULL /* "YTMDAEM2" */
#define YTM_WORKER_CFG_MAGIC  0x59544D574F524B31ULL /* "YTMWORK1" */

#define YTM_LOG_DIR           "/data/ytm-stream"
#define YTM_DAEMON_LOG        "/data/ytm-stream/ytm-daemon.log"
#define YTM_DAEMON_LOG_PREV   "/data/ytm-stream/ytm-daemon.log.1"
#define YTM_DAEMON_LOCK       "/data/ytm-stream/ytm-daemon.lock"
#define YTM_CONFIG_FILE       "/data/ytm-stream/config.json"
#define YTM_EQ_PROFILES_FILE  "/data/ytm-stream/eq-profiles.json"
#define YTM_TLS_CERT_FILE     "/data/ytm-stream/tls-cert.pem"
#define YTM_TLS_KEY_FILE      "/data/ytm-stream/tls-key.pem"
#define YTM_LOG_MAX_BYTES     (512u * 1024u)
#define YTM_DEFAULT_TARGET_MS 1100u
#define YTM_DEFAULT_PRIME_MS  1050u
#define YTM_JITTER_CAP_MS     4000u

/* Worker local ring buffer (inside SceShellUI): 200 ms cap, 100 ms target fill. */
#define YTM_WORKER_CAP_FRAMES    9600u
#define YTM_WORKER_TARGET_FRAMES 4800u
#define YTM_WORKER_PRIME_FRAMES  2560u
#define YTM_WORKER_MAX_CHUNK     1024u /* 4096 B max W_PCM payload */

/* External protocol messages (PC <-> PS5 daemon, TCP :9246) */
enum ytm_msg_type {
    YTM_MSG_HELLO   = 0x01, /* C->S: 44 B */
    YTM_MSG_ACK     = 0x02, /* S->C: 8 B  */
    YTM_MSG_PCM     = 0x03, /* C->S: N*4 B interleaved S16LE 48kHz stereo */
    YTM_MSG_PING    = 0x04, /* C->S: 8 B u64 ts_ms */
    YTM_MSG_PONG    = 0x05, /* S->C: 8 B u64 ts_ms */
    YTM_MSG_STATS   = 0x06, /* S->C: 40 B */
    YTM_MSG_RESET   = 0x07, /* C->S: 0 B */
    YTM_MSG_STOP    = 0x08, /* C->S: 0 B; flags=0 stop stream, flags=1 shutdown */

    /* Internal loopback protocol (PS5 daemon <-> SceShellUI worker, 127.0.0.1) */
    YTM_WMSG_HELLO  = 0x11, /* W->D: 36 B (u32 ver, u8 key[32]) */
    YTM_WMSG_ACK    = 0x12, /* D->W: 4 B (u32 status) */
    YTM_WMSG_PCM    = 0x13, /* D->W: N*4 B stereo S16LE */
    YTM_WMSG_RATE   = 0x14, /* D->W: 4 B (u32 step_q16) */
    YTM_WMSG_PLAY   = 0x15, /* D->W: 0 B; flags bit0 = play/open AudioOut */
    YTM_WMSG_RESET  = 0x16, /* D->W: 0 B; flush ring buffer & fade */
    YTM_WMSG_QUIT   = 0x17, /* D->W: 0 B; close AudioOut and exit pthread */
    YTM_WMSG_STATUS = 0x18, /* W->D: 32 B */
    YTM_WMSG_PING   = 0x19, /* D->W: 0 B */
};

#define YTM_HELLO_TAKEOVER    0x0001u
#define YTM_PCM_FLAG_SILENCE  0x0001u
#define YTM_STOP_SHUTDOWN     0x0001u
#define YTM_STOP_PREEMPTED    0x0002u /* daemon -> kicked sender: replaced by newer connection */
#define YTM_PLAY_ENABLE       0x0001u

enum ytm_ack_status {
    YTM_ACK_OK         = 0,
    YTM_ACK_RESERVED_1 = 1, /* legacy slot kept for wire ABI compatibility */
    YTM_ACK_BAD_FMT    = 2,
    YTM_ACK_BUSY       = 3,
    YTM_ACK_BAD_VER    = 4,
};

enum ytm_worker_state {
    YTM_WSTATE_DISCONNECTED = 0,
    YTM_WSTATE_IDLE         = 1,
    YTM_WSTATE_PLAYING      = 2,
    YTM_WSTATE_ERROR        = 3,
};

/* Patched in-memory by tools/deploy_stream.py from config.local.json (v2). */
struct YtmDaemonConfig {
    uint64_t magic;
    uint32_t version;
    uint16_t stream_port;
    uint16_t web_port;
    uint32_t target_buffer_ms;
    uint32_t prime_buffer_ms;
    uint8_t  reserved_tok[YTM_TOKEN_SIZE];
    char     reserved_ip[64];
    char     reserved_pin[24];
};

/* Patched in-memory by ytm_daemon before injecting ytm_worker.elf into SceShellUI. */
struct YtmWorkerConfig {
    uint64_t magic;
    uint32_t version;
    uint16_t ipc_port;
    uint16_t reserved;
    uint8_t  ipc_key[YTM_TOKEN_SIZE];

    /* Resolved dynamically inside SceShellUI by ytm_daemon */
    uint64_t fn_audio_out_init;
    uint64_t fn_audio_out_open;
    uint64_t fn_audio_out_output;
    uint64_t fn_audio_out_close;

    uint64_t fn_socket;
    uint64_t fn_connect;
    uint64_t fn_send;
    uint64_t fn_recv;
    uint64_t fn_poll;
    uint64_t fn_setsockopt;
    uint64_t fn_getsockopt;
    uint64_t fn_fcntl;
    uint64_t fn_close;
    uint64_t fn_error;
    uint64_t fn_usleep;
};

/* Little-endian helpers (no libc dependency). */
static inline uint16_t ytm_get_u16(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static inline uint32_t ytm_get_u32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void ytm_put_u16(uint8_t *p, uint16_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
}

static inline void ytm_put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void ytm_put_header(uint8_t out[YTM_HEADER_SIZE],
                                  uint8_t type, uint16_t flags, uint32_t length) {
    out[0] = YTM_PROTO_MAGIC;
    out[1] = type;
    ytm_put_u16(out + 2, flags);
    ytm_put_u32(out + 4, length);
}

static inline int ytm_const_eq(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0;
}

struct ytm_parser {
    uint8_t  header[YTM_HEADER_SIZE];
    uint8_t  payload[YTM_MAX_PAYLOAD];
    uint32_t used;
    uint32_t length;
};

typedef int (*ytm_frame_cb)(void *ctx, uint8_t type, uint16_t flags,
                            const uint8_t *payload, uint32_t length);

static inline void ytm_parser_reset(struct ytm_parser *p) {
    p->used = 0;
    p->length = 0;
}

/* Incremental bounded parser; returns 0 on framing error or callback rejection. */
static inline int ytm_parser_feed(struct ytm_parser *p, const uint8_t *data,
                                  size_t len, ytm_frame_cb cb, void *ctx) {
    while (len > 0) {
        uint32_t target = (p->used < YTM_HEADER_SIZE)
                              ? YTM_HEADER_SIZE
                              : (YTM_HEADER_SIZE + p->length);
        uint32_t need = target - p->used;
        size_t take = (len < (size_t)need) ? len : (size_t)need;

        if (p->used < YTM_HEADER_SIZE) {
            for (size_t i = 0; i < take; ++i) {
                p->header[p->used + i] = data[i];
            }
        } else {
            uint32_t off = p->used - YTM_HEADER_SIZE;
            for (size_t i = 0; i < take; ++i) {
                p->payload[off + i] = data[i];
            }
        }

        p->used += (uint32_t)take;
        data += take;
        len -= take;

        if (p->used == YTM_HEADER_SIZE) {
            if (p->header[0] != YTM_PROTO_MAGIC) {
                ytm_parser_reset(p);
                return 0;
            }
            p->length = ytm_get_u32(p->header + 4);
            if (p->length > YTM_MAX_PAYLOAD) {
                ytm_parser_reset(p);
                return 0;
            }
        }

        if (p->used == YTM_HEADER_SIZE + p->length) {
            uint8_t type = p->header[1];
            uint16_t flags = ytm_get_u16(p->header + 2);
            uint32_t plen = p->length;
            int ok = cb(ctx, type, flags, p->payload, plen);
            ytm_parser_reset(p);
            if (!ok) {
                return 0;
            }
        }
    }
    return 1;
}
