/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Minimal SceShellUI background-audio probe worker (Phase 3).
 *
 * - Pure freestanding C: zero libc, zero Mono, zero UI hooks, zero sockets.
 * - All callable addresses are resolved dynamically inside SceShellUI by
 *   probe_parent and patched into g_cfg before ELF injection.
 * - Plays a 440 Hz stereo sine tone at -20 dBFS (peak 3276) on AudioOut MAIN
 *   (user=0xff, type=0, grain=256, rate=48000, param=1) for duration_sec or
 *   until stop_path exists, then drains, closes AudioOut, and exits cleanly.
 */

#include "probe_config.h"
#include <stddef.h>
#include <stdint.h>

typedef int (*fn_audio_init_t)(void);
typedef int (*fn_audio_open_t)(int user_id, int type, int index,
                               unsigned len, unsigned freq, unsigned param);
typedef int (*fn_audio_output_t)(int handle, const void *ptr);
typedef int (*fn_audio_close_t)(int handle);

typedef int (*fn_open_t)(const char *path, int flags, ...);
typedef long (*fn_write_t)(int fd, const void *buf, size_t n);
typedef int (*fn_close_t)(int fd);
typedef int (*fn_access_t)(const char *path, int mode);
typedef int (*fn_unlink_t)(const char *path);
typedef int (*fn_usleep_t)(unsigned usec);

#define PROBE_O_WRONLY 0x0001
#define PROBE_O_CREAT  0x0200
#define PROBE_O_APPEND 0x0008
#define PROBE_F_OK     0

/* Patched by probe_parent inside the in-memory ELF image prior to load. */
__attribute__((used, section(".data")))
volatile struct ProbeConfig g_probe_cfg = {
    PROBE_CONFIG_MAGIC,
    1u,
    PROBE_DURATION_SEC,
    0u,
    0u, 0u, 0u, 0u,
    0u, 0u, 0u, 0u, 0u, 0u,
    PROBE_WORKER_LOG,
    PROBE_STOP_FILE,
    PROBE_RUNNING_FILE,
};

/*
 * 64-entry signed 16-bit full-cycle sine lookup table scaled to -20 dBFS
 * (amplitude = 3276, ~0.10 of int16 full scale). Pure integer math — avoids
 * libm and SSE assumptions inside SceShellUI.
 */
static const int16_t kSine64[64] = {
       0,   321,   639,   951,  1254,  1545,  1820,  2078,
    2316,  2532,  2724,  2890,  3027,  3135,  3213,  3260,
    3276,  3260,  3213,  3135,  3027,  2890,  2724,  2532,
    2316,  2078,  1820,  1545,  1254,   951,   639,   321,
       0,  -321,  -639,  -951, -1254, -1545, -1820, -2078,
   -2316, -2532, -2724, -2890, -3027, -3135, -3213, -3260,
   -3276, -3260, -3213, -3135, -3027, -2890, -2724, -2532,
   -2316, -2078, -1820, -1545, -1254,  -951,  -639,  -321,
};

struct LogBuf {
    char data[256];
    size_t len;
};

static void lb_reset(struct LogBuf *b) {
    b->len = 0;
}

static void lb_char(struct LogBuf *b, char c) {
    if (b->len + 1 < sizeof(b->data)) {
        b->data[b->len++] = c;
    }
}

static void lb_str(struct LogBuf *b, const char *s) {
    while (*s) {
        lb_char(b, *s++);
    }
}

static void lb_hex(struct LogBuf *b, uint64_t v, unsigned digits) {
    static const char hex[] = "0123456789abcdef";
    lb_str(b, "0x");
    for (unsigned i = digits; i > 0; --i) {
        lb_char(b, hex[(v >> ((i - 1u) * 4u)) & 0xfu]);
    }
}

static void lb_u64(struct LogBuf *b, uint64_t v) {
    char tmp[24];
    unsigned n = 0;
    if (v == 0) {
        lb_char(b, '0');
        return;
    }
    while (v > 0 && n < sizeof(tmp)) {
        tmp[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) {
        lb_char(b, tmp[--n]);
    }
}

static void log_line(int fd, fn_write_t fn_write, const struct LogBuf *b) {
    if (fd >= 0 && fn_write && b->len > 0) {
        (void)fn_write(fd, b->data, b->len);
    }
}

static int16_t sample_sine(uint32_t phase_q16) {
    /* Table index in [0, 63] from upper 6 bits; linear interp on next 10 bits. */
    uint32_t idx = (phase_q16 >> 16) & 63u;
    uint32_t frac = phase_q16 & 0xffffu;
    int32_t a = kSine64[idx];
    int32_t b = kSine64[(idx + 1u) & 63u];
    return (int16_t)(a + (((b - a) * (int32_t)frac) >> 16));
}

void *worker_main(void *arg) {
    (void)arg;

    volatile struct ProbeConfig *cfg = &g_probe_cfg;
    fn_audio_init_t fn_init     = (fn_audio_init_t)(uintptr_t)cfg->fn_audio_out_init;
    fn_audio_open_t fn_open_out = (fn_audio_open_t)(uintptr_t)cfg->fn_audio_out_open;
    fn_audio_output_t fn_output = (fn_audio_output_t)(uintptr_t)cfg->fn_audio_out_output;
    fn_audio_close_t fn_close_out = (fn_audio_close_t)(uintptr_t)cfg->fn_audio_out_close;

    fn_open_t fn_open     = (fn_open_t)(uintptr_t)cfg->fn_open;
    fn_write_t fn_write   = (fn_write_t)(uintptr_t)cfg->fn_write;
    fn_close_t fn_close   = (fn_close_t)(uintptr_t)cfg->fn_close;
    fn_access_t fn_access = (fn_access_t)(uintptr_t)cfg->fn_access;
    fn_unlink_t fn_unlink = (fn_unlink_t)(uintptr_t)cfg->fn_unlink;
    fn_usleep_t fn_usleep = (fn_usleep_t)(uintptr_t)cfg->fn_usleep;

    int log_fd = -1;
    if (fn_open) {
        log_fd = fn_open((const char *)cfg->log_path,
                         PROBE_O_WRONLY | PROBE_O_CREAT | PROBE_O_APPEND,
                         0666);
    }

    struct LogBuf lb;
    lb_reset(&lb);
    lb_str(&lb, "[probe-worker] START magic=");
    lb_hex(&lb, cfg->magic, 16);
    lb_str(&lb, " duration_s=");
    lb_u64(&lb, cfg->duration_sec);
    lb_char(&lb, '\n');
    log_line(log_fd, fn_write, &lb);

    if (!fn_init || !fn_open_out || !fn_output || !fn_close_out) {
        lb_reset(&lb);
        lb_str(&lb, "[probe-worker] ERROR missing AudioOut function pointer\n");
        log_line(log_fd, fn_write, &lb);
        goto cleanup;
    }

    int init_rc = fn_init();
    lb_reset(&lb);
    lb_str(&lb, "[probe-worker] sceAudioOutInit rc=");
    lb_hex(&lb, (uint32_t)init_rc, 8);
    lb_char(&lb, '\n');
    log_line(log_fd, fn_write, &lb);

    /* MAIN bus (user=0xff, type=0, index=0, grain=256, rate=48000, stereo S16 param=1). */
    int out = fn_open_out(0xff, 0, 0, 256u, 48000u, 1u);
    lb_reset(&lb);
    lb_str(&lb, "[probe-worker] sceAudioOutOpen(MAIN) rc=");
    lb_hex(&lb, (uint32_t)out, 8);
    lb_char(&lb, '\n');
    log_line(log_fd, fn_write, &lb);

    if (out < 0) {
        goto cleanup;
    }

    /*
     * 440 Hz across a 64-entry full-cycle table at 48000 Hz:
     * step_q16 = (440 * 64 * 65536) / 48000 = 38443.69 -> 38444.
     * 256 frames/grain -> 187.5 grains/sec.
     */
    const uint32_t step_q16 = 38444u;
    const uint32_t mask_q16 = (64u << 16) - 1u;
    uint32_t phase_q16 = 0;

    uint32_t duration_sec = cfg->duration_sec ? cfg->duration_sec : PROBE_DURATION_SEC;
    uint64_t total_grains = ((uint64_t)duration_sec * 48000ULL) / 256ULL;
    const uint64_t fade_grains = 4u; /* ~21 ms fade-in / fade-out */
    const uint64_t report_every = 938u; /* ~5.0 s */

    uint64_t passes = 0;
    uint64_t out_errors = 0;
    int last_rc = 0;
    int stopped_by_file = 0;

    int16_t pcm[256 * 2];

    for (uint64_t g = 0; g < total_grains; ++g) {
        if (fn_access && (g & 15u) == 0) {
            if (fn_access((const char *)cfg->stop_path, PROBE_F_OK) == 0) {
                stopped_by_file = 1;
                break;
            }
        }

        int32_t env_q8 = 256;
        if (g < fade_grains) {
            env_q8 = (int32_t)(((g + 1u) * 256ULL) / fade_grains);
        } else if (g + fade_grains >= total_grains) {
            uint64_t rem = total_grains - g;
            env_q8 = (int32_t)((rem * 256ULL) / fade_grains);
        }

        for (unsigned i = 0; i < 256u; ++i) {
            int16_t s = sample_sine(phase_q16);
            int16_t v = (int16_t)((s * env_q8) >> 8);
            pcm[i * 2u] = v;
            pcm[i * 2u + 1u] = v;
            phase_q16 = (phase_q16 + step_q16) & mask_q16;
        }

        last_rc = fn_output(out, pcm);
        ++passes;
        if (last_rc < 0) {
            ++out_errors;
            if (out_errors == 1u || out_errors == 10u) {
                lb_reset(&lb);
                lb_str(&lb, "[probe-worker] AudioOutOutput err rc=");
                lb_hex(&lb, (uint32_t)last_rc, 8);
                lb_str(&lb, " errs=");
                lb_u64(&lb, out_errors);
                lb_char(&lb, '\n');
                log_line(log_fd, fn_write, &lb);
            }
            if (out_errors >= 20u) {
                break;
            }
            if (fn_usleep) {
                (void)fn_usleep(5000u);
            }
        }

        if ((passes % report_every) == 0u) {
            lb_reset(&lb);
            lb_str(&lb, "[probe-worker] HEARTBEAT passes=");
            lb_u64(&lb, passes);
            lb_str(&lb, " errs=");
            lb_u64(&lb, out_errors);
            lb_str(&lb, " last_rc=");
            lb_hex(&lb, (uint32_t)last_rc, 8);
            lb_char(&lb, '\n');
            log_line(log_fd, fn_write, &lb);
        }
    }

    int drain_rc = fn_output(out, NULL);
    int close_rc = fn_close_out(out);

    lb_reset(&lb);
    lb_str(&lb, "[probe-worker] DONE passes=");
    lb_u64(&lb, passes);
    lb_str(&lb, " errs=");
    lb_u64(&lb, out_errors);
    lb_str(&lb, " stop_file=");
    lb_u64(&lb, (uint64_t)stopped_by_file);
    lb_str(&lb, " drain_rc=");
    lb_hex(&lb, (uint32_t)drain_rc, 8);
    lb_str(&lb, " close_rc=");
    lb_hex(&lb, (uint32_t)close_rc, 8);
    lb_char(&lb, '\n');
    log_line(log_fd, fn_write, &lb);

cleanup:
    if (fn_unlink) {
        (void)fn_unlink((const char *)cfg->running_path);
        if (fn_access && fn_access((const char *)cfg->stop_path, PROBE_F_OK) == 0) {
            (void)fn_unlink((const char *)cfg->stop_path);
        }
    }
    if (log_fd >= 0 && fn_close) {
        (void)fn_close(log_fd);
    }
    return NULL;
}
