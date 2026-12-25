/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * External PS5 streaming receiver daemon (ytm-stream.elf, v2 Phase 3).
 *
 * - Single-threaded poll() event loop owning:
 *     * TCP binary audio/control listener (:9246)
 *     * Embedded HTTPS/WSS Web UI + browser audio ingest (:9248, mbedTLS 3.6.8)
 *     * Loopback IPC to unchanged ytm_worker.elf (~7.9 KB) inside SceShellUI
 *     * 4000 ms jitter buffer, drift controller, float32 DSP (Volume/Mute ramp,
 *       3-band Biquad EQ, soft limiter, Peak/RMS meter), config.json (0600),
 *       and 512 KB rotating log (0600).
 */

#include "../protocol/ytm_proto.h"
#include "../protocol/jitter_buffer.h"
#include "../dsp/ytm_dsp.h"
#include "ytm_config.h"
#include "../tls/ytm_tls.h"
#include "../web/ytm_web.h"
#include "../vendor/shellui-loader/stable_shellui_injector.hpp"

#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <time.h>
#include <unistd.h>

extern "C" {
#include <ps5/kernel.h>
#include <ps5/nid.h>
#include "ytm_worker_blob.h"

int overlay_abort_requested = 0;
int sceKernelSetProcessName(const char *name);
int sceKernelSendNotificationRequest(int device, void *req, std::size_t size, int blocking);
void arc4random_buf(void *buf, std::size_t nbytes);
}

#define YTM_SETUP_PIN_FILE "/data/ytm-stream/setup-pin.txt"

extern "C" __attribute__((used, section(".data")))
volatile struct YtmDaemonConfig g_daemon_cfg = {
    YTM_DAEMON_CFG_MAGIC,
    2u,
    YTM_DEFAULT_PORT,
    YTM_DEFAULT_WEB_PORT,
    YTM_DEFAULT_TARGET_MS,
    YTM_DEFAULT_PRIME_MS,
    {0},
    "",
    "",
};

namespace {

struct NotifyRequest {
    char unused[45];
    char message[3075];
};

FILE *g_log = nullptr;
std::size_t g_log_bytes = 0;
volatile std::sig_atomic_t g_sig_stop = 0;

void on_signal(int) {
    g_sig_stop = 1;
}

std::uint64_t now_ms() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<std::uint64_t>(ts.tv_sec) * 1000ULL +
           static_cast<std::uint64_t>(ts.tv_nsec) / 1000000ULL;
}

FILE *open_log_0600() {
    int fd = open(YTM_DAEMON_LOG, O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (fd < 0) return nullptr;
    (void)chmod(YTM_DAEMON_LOG, 0600);
    FILE *f = fdopen(fd, "a");
    if (!f) { close(fd); return nullptr; }
    return f;
}

void log_open() {
    struct stat st{};
    g_log_bytes = (stat(YTM_DAEMON_LOG, &st) == 0 && st.st_size > 0)
                      ? static_cast<std::size_t>(st.st_size)
                      : 0u;
    g_log = open_log_0600();
}

void log_rotate_if_needed() {
    if (g_log_bytes < YTM_LOG_MAX_BYTES) return;
    if (g_log) {
        std::fclose(g_log);
        g_log = nullptr;
    }
    (void)unlink(YTM_DAEMON_LOG_PREV);
    (void)rename(YTM_DAEMON_LOG, YTM_DAEMON_LOG_PREV);
    g_log_bytes = 0;
    g_log = open_log_0600();
}

void log_msg(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[yt2k] %s\n", buf);
    std::fflush(stderr);
    log_rotate_if_needed();
    if (g_log) {
        int n = std::fprintf(g_log, "[yt2k ms=%llu] %s\n",
                             static_cast<unsigned long long>(now_ms()), buf);
        if (n > 0) g_log_bytes += static_cast<std::size_t>(n);
        std::fflush(g_log);
    }
}

void notify(const char *fmt, ...) {
    NotifyRequest req{};
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(req.message, sizeof(req.message), fmt, ap);
    va_end(ap);
    (void)sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}

void write_setup_pin_file(const char *pin) {
    int fd = open(YTM_SETUP_PIN_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return;
    (void)write(fd, pin, std::strlen(pin));
    (void)write(fd, "\n", 1);
    close(fd);
    (void)chmod(YTM_SETUP_PIN_FILE, 0600);
}

struct ProcIdentity {
    pid_t pid = -1;
    std::uint64_t epoch = 0;
};

bool find_shellui(ProcIdentity &out) {
    out = {};
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    std::size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0) != 0 || size == 0 || size > 16u * 1024u * 1024u) return false;
    size += size / 4u;
    auto *data = static_cast<unsigned char *>(std::malloc(size));
    if (!data) return false;
    unsigned matches = 0;
    if (sysctl(mib, 4, data, &size, nullptr, 0) == 0) {
        for (std::size_t at = 0; at + sizeof(kinfo_proc) <= size;) {
            const auto *p = reinterpret_cast<const kinfo_proc *>(data + at);
            if (p->ki_structsize < static_cast<int>(sizeof(kinfo_proc)) ||
                static_cast<std::size_t>(p->ki_structsize) > size - at) break;
            if (std::strcmp(p->ki_comm, "SceShellUI") == 0) {
                out.pid = p->ki_pid;
                out.epoch = static_cast<std::uint64_t>(p->ki_start.tv_sec) * 1000000ULL +
                            static_cast<std::uint64_t>(p->ki_start.tv_usec);
                ++matches;
            }
            at += static_cast<std::size_t>(p->ki_structsize);
        }
    }
    std::free(data);
    return matches == 1 && out.pid > 1 && out.epoch != 0;
}

bool valid_addr(std::uint64_t a) {
    return a >= 0x10000ULL && a < 0x800000000000ULL;
}

std::uint64_t resolve_in_module(pid_t pid, std::uint32_t handle, const char *sym) {
    if (!handle) return 0;
    std::uint64_t addr = static_cast<std::uint64_t>(kernel_dynlib_dlsym(pid, handle, sym));
    if (valid_addr(addr)) return addr;
    char nid[12]{};
    if (nid_encode(sym, nid)) {
        addr = static_cast<std::uint64_t>(kernel_dynlib_resolve(pid, handle, nid));
        if (valid_addr(addr)) return addr;
    }
    return 0;
}

std::uint64_t resolve_in_handles(pid_t pid, const std::uint32_t *handles, std::size_t n, const char *sym) {
    for (std::size_t i = 0; i < n; ++i) {
        std::uint64_t a = resolve_in_module(pid, handles[i], sym);
        if (a != 0) return a;
    }
    return 0;
}

bool set_nonblocking(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0) return true;
    int one = 1;
    return setsockopt(fd, SOL_SOCKET, 0x1200, &one, sizeof(one)) == 0;
}

void prep_socket(int fd) {
    int one = 1;
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    (void)set_nonblocking(fd);
}

int bind_listener(std::uint32_t bind_ip_nbo, std::uint16_t port, std::uint16_t *actual_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
    (void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
    sockaddr_in addr{};
    addr.sin_len = sizeof(addr);
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    addr.sin_addr.s_addr = bind_ip_nbo;
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(fd, 6) != 0) {
        close(fd);
        return -1;
    }
    if (actual_port) {
        sockaddr_in bound{};
        socklen_t blen = sizeof(bound);
        if (getsockname(fd, reinterpret_cast<sockaddr *>(&bound), &blen) != 0) {
            close(fd);
            return -1;
        }
        *actual_port = ntohs(bound.sin_port);
    }
    (void)set_nonblocking(fd);
    return fd;
}

bool send_all_blocking(int fd, const void *buf, std::size_t len, int timeout_ms) {
    const auto *p = static_cast<const std::uint8_t *>(buf);
    std::uint64_t deadline = now_ms() + static_cast<std::uint64_t>(timeout_ms);
    while (len > 0) {
        ssize_t n = send(fd, p, len, MSG_DONTWAIT);
        if (n > 0) { p += static_cast<std::size_t>(n); len -= static_cast<std::size_t>(n); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (now_ms() >= deadline) return false;
            pollfd pfd{fd, POLLOUT, 0};
            (void)poll(&pfd, 1, 20);
            continue;
        }
        return false;
    }
    return true;
}

struct TxBuf {
    std::uint8_t data[32768]{};
    std::size_t len = 0;

    bool flush(int fd) {
        if (fd < 0) return false;
        while (len > 0) {
            ssize_t n = send(fd, data, len, MSG_DONTWAIT);
            if (n > 0) {
                std::size_t sent = static_cast<std::size_t>(n);
                std::memmove(data, data + sent, len - sent);
                len -= sent;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return true;
            return false;
        }
        return true;
    }

    bool queue(int fd, std::uint8_t type, std::uint16_t flags,
               const void *payload, std::uint32_t plen) {
        if (len + YTM_HEADER_SIZE + plen > sizeof(data)) {
            if (!flush(fd)) return false;
            if (len + YTM_HEADER_SIZE + plen > sizeof(data)) return false;
        }
        ytm_put_header(data + len, type, flags, plen);
        if (plen > 0 && payload) std::memcpy(data + len + YTM_HEADER_SIZE, payload, plen);
        len += YTM_HEADER_SIZE + plen;
        return flush(fd);
    }
};

struct DaemonState {
    int ipc_listen = -1;
    int ext_listen = -1;
    int web_listen = -1;
    int w_fd = -1;
    int c_fd = -1;
    int ws_sender_slot = -1;
    char sender_kind[32]{"None"};
    char sender_ip[40]{};

    YtmPersistentConfig pcfg{};
    YtmEqProfileStore eq_profiles{};
    std::uint8_t ipc_key[YTM_TOKEN_SIZE]{};
    bool has_allowed_ip = false;
    std::uint32_t allowed_ip_nbo = 0;

    bool w_authed = false;
    bool c_authed = false;
    bool w_play_on = false;
    bool shutdown_req = false;

    std::uint64_t start_ms = 0;
    std::uint64_t w_accept_ms = 0;
    std::uint64_t c_last_rx_ms = 0;
    std::uint64_t last_rate_ms = 0;
    std::uint64_t last_stats_ms = 0;
    std::uint64_t last_meter_ms = 0;

    std::uint32_t w_audio_state = 0;
    std::uint32_t w_queued_frames = 0;
    std::uint32_t w_underruns = 0;
    std::uint32_t w_overflows = 0;
    std::uint32_t w_ratio_q16 = 65536u;
    std::uint32_t w_last_audio_rc = 0;
    std::uint32_t w_audio_errors = 0;
    std::uint32_t w_grains = 0;

    ytm_dsp_meter last_meter{};
    ytm_parser w_parser{};
    ytm_parser c_parser{};
    TxBuf w_tx{};
    TxBuf c_tx{};
    ytm_jitter_buf jb{};
    ytm_dsp dsp{};
    ytm_tls::ServerContext tls{};
    YtmWebServer web{};

    int pending_fd = -1;
    char pending_ip[40]{};
    std::uint64_t pending_accept_ms = 0;
    ytm_parser pending_parser{};

    bool has_active_sender() const { return c_fd >= 0 || ws_sender_slot >= 0; }

    void drop_pending(const char *reason) {
        if (pending_fd >= 0) {
            log_msg("PENDING closed: %s", reason);
            close(pending_fd);
            pending_fd = -1;
        }
        pending_ip[0] = '\0';
        ytm_parser_reset(&pending_parser);
    }

    void drop_client(const char *reason) {
        if (c_fd >= 0) {
            log_msg("TCP CLIENT closed: %s", reason);
            close(c_fd);
            c_fd = -1;
        }
        c_authed = false;
        c_tx.len = 0;
        ytm_parser_reset(&c_parser);
        if (ws_sender_slot < 0) {
            std::snprintf(sender_kind, sizeof(sender_kind), "None");
            sender_ip[0] = '\0';
            ytm_dsp_reset_state(&dsp);
        }
    }

    void drop_any_sender(const char *reason, bool preempted = false) {
        if (c_fd >= 0) {
            if (preempted && c_authed) {
                (void)c_tx.queue(c_fd, YTM_MSG_STOP, YTM_STOP_PREEMPTED, nullptr, 0u);
            }
            drop_client(reason);
        }
        if (ws_sender_slot >= 0) {
            int s = ws_sender_slot;
            ws_sender_slot = -1;
            if (preempted) web.close_slot_with_ws_code(s, 4001u, "replaced by new sender");
            else web.close_slot(s);
            std::snprintf(sender_kind, sizeof(sender_kind), "None");
            sender_ip[0] = '\0';
            ytm_dsp_reset_state(&dsp);
        }
    }

    void drop_worker(const char *reason) {
        if (w_fd >= 0) {
            log_msg("WORKER closed: %s", reason);
            close(w_fd);
            w_fd = -1;
        }
        w_authed = false;
        w_play_on = false;
        w_audio_state = YTM_WSTATE_DISCONNECTED;
        w_queued_frames = 0;
        w_tx.len = 0;
        ytm_parser_reset(&w_parser);
    }

    std::uint32_t reported_worker_state() const {
        if (!w_authed) return YTM_WSTATE_DISCONNECTED;
        if (w_audio_state == 3u) return YTM_WSTATE_ERROR;
        if (w_audio_state == 2u) return YTM_WSTATE_PLAYING;
        return YTM_WSTATE_IDLE;
    }

    void send_ack_to(int fd, std::uint16_t status) {
        std::uint8_t p[YTM_HEADER_SIZE + 8];
        ytm_put_header(p, YTM_MSG_ACK, 0u, 8u);
        ytm_put_u16(p + 8, YTM_PROTO_VERSION);
        ytm_put_u16(p + 10, status);
        ytm_put_u32(p + 12, reported_worker_state());
        (void)send(fd, p, sizeof(p), MSG_DONTWAIT);
    }

    void send_worker_play(bool enable) {
        if (!w_authed || w_fd < 0) return;
        w_play_on = enable;
        (void)w_tx.queue(w_fd, YTM_WMSG_PLAY, enable ? YTM_PLAY_ENABLE : 0u, nullptr, 0u);
    }

    void apply_dsp_from_cfg() {
        ytm_dsp_settings s{};
        s.volume_pct = pcfg.volume_pct;
        s.muted = pcfg.muted;
        std::memcpy(s.eq_db, pcfg.eq_db, sizeof(s.eq_db));
        ytm_dsp_apply_settings(&dsp, &s);
    }

    void send_stats() {
        std::uint32_t q_ms = (jb.count * 1000u) / YTM_SAMPLE_RATE;
        std::uint32_t total_und = jb.underruns + w_underruns;
        std::uint32_t total_ovf = jb.overflows + w_overflows;

        log_msg("STATS src=%s q_ms=%u w_q=%u und=%u ovf=%u slip=%u ratio_q16=%u vol=%d%s eq=(%.1f,%.1f,%.1f) w_state=%u grains=%u",
                sender_kind, q_ms, w_queued_frames, total_und, total_ovf,
                jb.slipped_frames, jb.step_q16,
                pcfg.volume_pct, pcfg.muted ? "M" : "",
                double(pcfg.eq_db[1]), double(pcfg.eq_db[5]), double(pcfg.eq_db[8]),
                reported_worker_state(), w_grains);

        if (c_authed && c_fd >= 0) {
            std::uint8_t p[40];
            ytm_put_u32(p + 0,  q_ms);
            ytm_put_u32(p + 4,  w_queued_frames);
            ytm_put_u32(p + 8,  total_und);
            ytm_put_u32(p + 12, total_ovf);
            ytm_put_u32(p + 16, jb.slipped_frames);
            ytm_put_u32(p + 20, jb.step_q16);
            ytm_put_u32(p + 24, reported_worker_state());
            ytm_put_u32(p + 28, w_last_audio_rc);
            ytm_put_u32(p + 32, w_audio_errors);
            ytm_put_u32(p + 36, jb.primed ? 1u : 0u);
            (void)c_tx.queue(c_fd, YTM_MSG_STATS, 0u, p, sizeof(p));
        }
    }
};

/* ---- Web Server Callbacks ---- */

void web_fill_status(void *ctx, char *out, std::size_t cap, bool authed) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (!authed) {
        std::snprintf(out, cap, "{\"authed\":false,\"auth_required\":true}");
        return;
    }
    std::uint32_t q_ms = (d->jb.count * 1000u) / YTM_SAMPLE_RATE;
    std::uint64_t up_s = (now_ms() - d->start_ms) / 1000ULL;
    long ppm = static_cast<long>(((static_cast<double>(d->jb.step_q16) / 65536.0) - 1.0) * 1000000.0);
    char eq_json[128];
    ytm_cfg::format_eq_json(d->pcfg.eq_db, eq_json, sizeof(eq_json));
    std::snprintf(
        out, cap,
        "{\"authed\":true,\"auth_required\":%s,\"tcp_auth_required\":%s,\"uptime_s\":%llu,\"q_ms\":%u,\"target_ms\":%u,\"prime_ms\":%u,"
        "\"w_q_frames\":%u,\"underruns\":%u,\"overflows\":%u,\"slipped\":%u,"
        "\"ratio_q16\":%u,\"ppm\":%ld,\"w_state\":%u,\"audio_errs\":%u,"
        "\"sender_active\":%s,\"sender_kind\":\"%s\","
        "\"volume_pct\":%d,\"muted\":%s,\"eq\":%s,"
        "\"peak_l\":%.4f,\"peak_r\":%.4f,\"rms_l\":%.4f,\"rms_r\":%.4f,"
        "\"stream_port\":%u,\"web_port\":%u,\"allowed_sender_ip\":\"%s\"}",
        d->pcfg.web_auth ? "true" : "false",
        d->pcfg.tcp_auth ? "true" : "false",
        static_cast<unsigned long long>(up_s), q_ms,
        unsigned(d->pcfg.target_buffer_ms), unsigned(d->pcfg.prime_buffer_ms),
        d->w_queued_frames, d->jb.underruns + d->w_underruns, d->jb.overflows + d->w_overflows,
        d->jb.slipped_frames, d->jb.step_q16, ppm, d->reported_worker_state(), d->w_audio_errors,
        d->has_active_sender() ? "true" : "false", d->sender_kind,
        d->pcfg.volume_pct, d->pcfg.muted ? "true" : "false",
        eq_json,
        double(d->last_meter.peak_l), double(d->last_meter.peak_r),
        double(d->last_meter.rms_l), double(d->last_meter.rms_r),
        unsigned(d->pcfg.stream_port), unsigned(d->pcfg.web_port),
        d->pcfg.allowed_sender_ip);
}

bool web_set_audio(void *ctx, int has_vol, int vol, int has_mute, int mute,
                   int has_eq, const float eq[YTM_EQ_BANDS]) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (has_vol) {
        if (vol < 0) vol = 0;
        if (vol > 150) vol = 150;
        d->pcfg.volume_pct = vol;
    }
    if (has_mute) d->pcfg.muted = mute ? 1 : 0;
    if (has_eq == 1) {
        for (int b = 0; b < YTM_EQ_BANDS; ++b) {
            d->pcfg.eq_db[b] = ytm_dsp_clampf(eq[b], -12.0f, 12.0f);
        }
    } else if (has_eq == 2) {
        if (eq[0] > 0.5f) d->pcfg.eq_db[1] = ytm_dsp_clampf(eq[1], -12.0f, 12.0f);
        if (eq[2] > 0.5f) d->pcfg.eq_db[5] = ytm_dsp_clampf(eq[5], -12.0f, 12.0f);
        if (eq[3] > 0.5f) d->pcfg.eq_db[8] = ytm_dsp_clampf(eq[8], -12.0f, 12.0f);
    }
    d->apply_dsp_from_cfg();
    (void)ytm_cfg::save_file(YTM_CONFIG_FILE, d->pcfg);
    return true;
}

void web_fill_profiles(void *ctx, char *out, std::size_t cap) {
    ytm_cfg::serialize_eq_profiles(static_cast<DaemonState *>(ctx)->eq_profiles, out, cap);
}

bool web_update_eq_profile(void *ctx, const char *action, const char *raw_name,
                           const float eq[YTM_EQ_BANDS], char *resp, std::size_t cap) {
    auto *d = static_cast<DaemonState *>(ctx);
    char name[25]{};
    if (!ytm_cfg::sanitize_profile_name(raw_name, name)) {
        std::snprintf(resp, cap, "{\"error\":\"invalid name (use 1-24 letters, digits, spaces, _-+())\"}");
        return false;
    }
    YtmEqProfileStore &st = d->eq_profiles;
    int found = -1;
    for (int i = 0; i < st.count; ++i) {
        if (strcasecmp(st.items[i].name, name) == 0) { found = i; break; }
    }
    if (std::strcmp(action, "save") == 0) {
        int idx = found;
        if (idx < 0) {
            if (st.count >= YTM_MAX_EQ_PROFILES) {
                std::snprintf(resp, cap, "{\"error\":\"max 12 custom profiles reached\"}");
                return false;
            }
            idx = st.count++;
        }
        std::memcpy(st.items[idx].name, name, sizeof(name));
        for (int b = 0; b < YTM_EQ_BANDS; ++b) st.items[idx].eq_db[b] = ytm_dsp_clampf(eq[b], -12.0f, 12.0f);
        (void)ytm_cfg::save_eq_profiles(YTM_EQ_PROFILES_FILE, st);
        ytm_cfg::serialize_eq_profiles(st, resp, cap);
        return true;
    }
    if (std::strcmp(action, "delete") == 0) {
        if (found < 0) {
            std::snprintf(resp, cap, "{\"error\":\"profile not found\"}");
            return false;
        }
        for (int i = found; i + 1 < st.count; ++i) st.items[i] = st.items[i + 1];
        --st.count;
        (void)ytm_cfg::save_eq_profiles(YTM_EQ_PROFILES_FILE, st);
        ytm_cfg::serialize_eq_profiles(st, resp, cap);
        return true;
    }
    std::snprintf(resp, cap, "{\"error\":\"unknown action\"}");
    return false;
}

bool web_set_latency(void *ctx, const char *preset, long target_ms, long prime_ms) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (preset && preset[0]) {
        if (std::strcmp(preset, "low") == 0) { target_ms = 600; prime_ms = 550; }
        else if (std::strcmp(preset, "tight") == 0) { target_ms = 1100; prime_ms = 1050; }
        else if (std::strcmp(preset, "balanced") == 0) { target_ms = 1600; prime_ms = 1500; }
        else if (std::strcmp(preset, "safe") == 0) { target_ms = 2500; prime_ms = 2300; }
        else return false;
    }
    if (target_ms < 400 || target_ms > 3000) return false;
    if (prime_ms < 200) prime_ms = target_ms > 50 ? target_ms - 50 : target_ms;
    if (prime_ms > target_ms) prime_ms = target_ms;
    d->pcfg.target_buffer_ms = static_cast<std::uint32_t>(target_ms);
    d->pcfg.prime_buffer_ms = static_cast<std::uint32_t>(prime_ms);
    ytm_jb_set_latency(&d->jb, d->pcfg.target_buffer_ms, d->pcfg.prime_buffer_ms);
    (void)ytm_cfg::save_file(YTM_CONFIG_FILE, d->pcfg);
    log_msg("Latency updated: target=%ums prime=%ums", unsigned(d->pcfg.target_buffer_ms), unsigned(d->pcfg.prime_buffer_ms));
    return true;
}

bool web_control(void *ctx, const char *action) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (std::strcmp(action, "reset") == 0) {
        ytm_jb_reset(&d->jb);
        ytm_dsp_reset_state(&d->dsp);
        if (d->w_authed) (void)d->w_tx.queue(d->w_fd, YTM_WMSG_RESET, 0u, nullptr, 0u);
        log_msg("WEB requested RESET");
        return true;
    }
    if (std::strcmp(action, "takeover_drop") == 0) {
        d->drop_any_sender("web disconnect");
        return true;
    }
    if (std::strcmp(action, "stop") == 0) {
        d->drop_any_sender("web stop");
        ytm_jb_reset(&d->jb);
        d->send_worker_play(false);
        log_msg("WEB requested STOP");
        return true;
    }
    if (std::strcmp(action, "shutdown") == 0) {
        log_msg("WEB requested full SHUTDOWN");
        d->shutdown_req = true;
        return true;
    }
    return false;
}

bool web_update_settings(void *ctx, const char *new_pin, int has_ip, const char *ip,
                         bool regen_token, bool regen_cert, int disable_auth,
                         int has_tcp_auth, int tcp_auth,
                         char *resp_json, std::size_t resp_cap) {
    auto *d = static_cast<DaemonState *>(ctx);
    bool dirty = false;
    if (disable_auth) {
        d->pcfg.web_auth = 0;
        (void)unlink(YTM_SETUP_PIN_FILE);
        dirty = true;
        log_msg("WARNING: Web UI authentication DISABLED (open to LAN/Tailnet)");
    }
    if (has_tcp_auth) {
        d->pcfg.tcp_auth = tcp_auth ? 1 : 0;
        dirty = true;
        log_msg("%s", d->pcfg.tcp_auth
                          ? "TCP :9246 token authentication ENABLED"
                          : "WARNING: TCP :9246 token authentication DISABLED (open to LAN/Tailnet)");
    }
    if (new_pin && new_pin[0]) {
        if (std::strlen(new_pin) < 4) {
            std::snprintf(resp_json, resp_cap, "{\"error\":\"pin too short\"}");
            return false;
        }
        ytm_cfg::set_pin(d->pcfg, new_pin);
        d->pcfg.web_auth = 1;
        (void)unlink(YTM_SETUP_PIN_FILE);
        dirty = true;
        log_msg("Web UI PIN updated & authentication enabled");
    }
    if (has_ip) {
        if (ip && ip[0]) {
            in_addr a{};
            if (inet_pton(AF_INET, ip, &a) != 1) {
                std::snprintf(resp_json, resp_cap, "{\"error\":\"invalid IPv4\"}");
                return false;
            }
            d->has_allowed_ip = true;
            d->allowed_ip_nbo = a.s_addr;
            std::snprintf(d->pcfg.allowed_sender_ip, sizeof(d->pcfg.allowed_sender_ip), "%s", ip);
        } else {
            d->has_allowed_ip = false;
            d->allowed_ip_nbo = 0;
            d->pcfg.allowed_sender_ip[0] = '\0';
        }
        dirty = true;
    }
    if (regen_token) {
        arc4random_buf(d->pcfg.auth_token, YTM_TOKEN_SIZE);
        dirty = true;
        char tok_hex[65];
        ytm_cfg::bytes_to_hex(d->pcfg.auth_token, YTM_TOKEN_SIZE, tok_hex);
        std::snprintf(resp_json, resp_cap, "{\"ok\":true,\"auth_token\":\"%s\"}", tok_hex);
    }
    if (regen_cert) {
        int err = 0;
        if (!d->tls.generate_and_save(YTM_TLS_CERT_FILE, YTM_TLS_KEY_FILE, &err)) {
            std::snprintf(resp_json, resp_cap, "{\"error\":\"cert gen failed %d\"}", err);
            return false;
        }
        log_msg("Regenerated self-signed TLS certificate");
    }
    if (dirty) (void)ytm_cfg::save_file(YTM_CONFIG_FILE, d->pcfg);
    return true;
}

bool web_ws_claim(void *ctx, int slot, const char *ip, const char *kind, bool) {
    auto *d = static_cast<DaemonState *>(ctx);
    const bool replaced = d->has_active_sender();
    if (replaced) d->drop_any_sender("replaced by browser sender", true);
    d->ws_sender_slot = slot;
    d->c_last_rx_ms = now_ms();
    std::snprintf(d->sender_kind, sizeof(d->sender_kind), "%s", kind);
    std::snprintf(d->sender_ip, sizeof(d->sender_ip), "%s", ip ? ip : "");
    ytm_jb_reset(&d->jb);
    ytm_dsp_reset_state(&d->dsp);
    if (d->w_authed) {
        (void)d->w_tx.queue(d->w_fd, YTM_WMSG_RESET, 0u, nullptr, 0u);
        d->send_worker_play(true);
    }
    log_msg("WS SENDER active: %s%s", d->sender_kind, replaced ? " (takeover)" : "");
    return true;
}

void web_ws_release(void *ctx, int slot) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (d->ws_sender_slot == slot) {
        log_msg("WS SENDER disconnected: %s", d->sender_kind);
        d->ws_sender_slot = -1;
        std::snprintf(d->sender_kind, sizeof(d->sender_kind), "None");
        d->sender_ip[0] = '\0';
        ytm_dsp_reset_state(&d->dsp);
    }
}

void web_ws_pcm(void *ctx, int slot, const std::uint8_t *pcm, std::uint32_t len) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (d->ws_sender_slot != slot) return;
    d->c_last_rx_ms = now_ms();
    if (!d->w_play_on && d->w_authed) d->send_worker_play(true);
    ytm_jb_push(&d->jb, pcm, len);
}

void web_ws_control(void *ctx, int slot, const char *cmd) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (d->ws_sender_slot != slot) return;
    if (std::strcmp(cmd, "reset") == 0) {
        ytm_jb_reset(&d->jb);
        ytm_dsp_reset_state(&d->dsp);
        if (d->w_authed) (void)d->w_tx.queue(d->w_fd, YTM_WMSG_RESET, 0u, nullptr, 0u);
    } else if (std::strcmp(cmd, "stop") == 0) {
        ytm_jb_reset(&d->jb);
        d->send_worker_play(false);
    }
}

bool web_auth_required(void *ctx) {
    return static_cast<DaemonState *>(ctx)->pcfg.web_auth != 0;
}

bool web_verify_pin(void *ctx, const char *pin) {
    return ytm_cfg::verify_pin(static_cast<DaemonState *>(ctx)->pcfg, pin);
}

bool web_verify_bearer(void *ctx, const char *tok_hex) {
    std::uint8_t cand[YTM_TOKEN_SIZE];
    if (!ytm_cfg::hex_to_bytes(tok_hex, cand, sizeof(cand))) return false;
    return ytm_const_eq(cand, static_cast<DaemonState *>(ctx)->pcfg.auth_token, YTM_TOKEN_SIZE) != 0;
}

void web_on_login(void *) {}
void web_log(void *, const char *msg) { log_msg("WEB: %s", msg); }

/* ---- Worker & TCP Protocol Handlers ---- */

int on_worker_frame(void *ctx, std::uint8_t type, std::uint16_t,
                    const std::uint8_t *payload, std::uint32_t len) {
    auto *d = static_cast<DaemonState *>(ctx);
    if (!d->w_authed) {
        if (type != YTM_WMSG_HELLO || len != 4u + YTM_TOKEN_SIZE) return 0;
        if (ytm_get_u32(payload) != YTM_PROTO_VERSION) return 0;
        if (!ytm_const_eq(payload + 4, d->ipc_key, YTM_TOKEN_SIZE)) return 0;
        d->w_authed = true;
        std::uint8_t ack[4];
        ytm_put_u32(ack, 0u);
        log_msg("WORKER authenticated over loopback");
        return d->w_tx.queue(d->w_fd, YTM_WMSG_ACK, 0u, ack, sizeof(ack)) ? 1 : 0;
    }
    if (type == YTM_WMSG_STATUS && len == 32u) {
        d->w_audio_state   = ytm_get_u32(payload + 0);
        d->w_queued_frames = ytm_get_u32(payload + 4);
        d->w_underruns     = ytm_get_u32(payload + 8);
        d->w_overflows     = ytm_get_u32(payload + 12);
        d->w_ratio_q16     = ytm_get_u32(payload + 16);
        d->w_last_audio_rc = ytm_get_u32(payload + 20);
        d->w_audio_errors  = ytm_get_u32(payload + 24);
        d->w_grains        = ytm_get_u32(payload + 28);
        return 1;
    }
    return 0;
}

int validate_hello(const DaemonState *d, std::uint8_t type, const std::uint8_t *payload, std::uint32_t len) {
    if (type != YTM_MSG_HELLO || len != 12u + YTM_TOKEN_SIZE) return YTM_ACK_BAD_VER;
    std::uint16_t ver = ytm_get_u16(payload + 0);
    std::uint16_t ch  = ytm_get_u16(payload + 2);
    std::uint32_t sr  = ytm_get_u32(payload + 4);
    std::uint32_t fmt = ytm_get_u32(payload + 8);
    if (ver != YTM_PROTO_VERSION) return YTM_ACK_BAD_VER;
    if (ch != YTM_CHANNELS || sr != YTM_SAMPLE_RATE || fmt != YTM_FMT_S16LE) return YTM_ACK_BAD_FMT;
    if (d->pcfg.tcp_auth && !ytm_const_eq(payload + 12, d->pcfg.auth_token, YTM_TOKEN_SIZE)) return YTM_ACK_BAD_TOKEN;
    return YTM_ACK_OK;
}

int on_pending_frame(void *ctx, std::uint8_t type, std::uint16_t,
                     const std::uint8_t *payload, std::uint32_t len) {
    auto *d = static_cast<DaemonState *>(ctx);
    int st = validate_hello(d, type, payload, len);
    if (st != YTM_ACK_OK) {
        log_msg("PENDING rejected status=%d", st);
        d->send_ack_to(d->pending_fd, static_cast<std::uint16_t>(st));
        return 0;
    }
    /* Latest authenticated connection always wins (kills prior sender with PREEMPTED). */
    const bool replaced = d->has_active_sender();
    int promoted = d->pending_fd;
    char pip[40];
    std::memcpy(pip, d->pending_ip, sizeof(pip));
    d->pending_fd = -1;
    d->pending_ip[0] = '\0';
    ytm_parser_reset(&d->pending_parser);

    if (replaced) d->drop_any_sender("replaced by new TCP sender", true);
    d->c_fd = promoted;
    d->c_authed = true;
    d->c_last_rx_ms = now_ms();
    d->c_tx.len = 0;
    std::snprintf(d->sender_kind, sizeof(d->sender_kind), "TCP Sender");
    std::snprintf(d->sender_ip, sizeof(d->sender_ip), "%s", pip);
    ytm_parser_reset(&d->c_parser);
    ytm_jb_reset(&d->jb);
    ytm_dsp_reset_state(&d->dsp);
    if (d->w_authed) {
        (void)d->w_tx.queue(d->w_fd, YTM_WMSG_RESET, 0u, nullptr, 0u);
        d->send_worker_play(true);
    }
    d->send_ack_to(d->c_fd, YTM_ACK_OK);
    log_msg("TCP CLIENT authenticated%s", replaced ? " (takeover)" : "");
    return 2;
}

int on_client_frame(void *ctx, std::uint8_t type, std::uint16_t flags,
                    const std::uint8_t *payload, std::uint32_t len) {
    auto *d = static_cast<DaemonState *>(ctx);
    d->c_last_rx_ms = now_ms();
    if (type == YTM_MSG_PCM) {
        if ((len & 3u) != 0u) return 0;
        if (!d->w_play_on && d->w_authed) d->send_worker_play(true);
        ytm_jb_push(&d->jb, payload, len);
        return 1;
    }
    if (type == YTM_MSG_PING) return d->c_tx.queue(d->c_fd, YTM_MSG_PONG, 0u, payload, len) ? 1 : 0;
    if (type == YTM_MSG_RESET) {
        ytm_jb_reset(&d->jb);
        ytm_dsp_reset_state(&d->dsp);
        if (d->w_authed) (void)d->w_tx.queue(d->w_fd, YTM_WMSG_RESET, 0u, nullptr, 0u);
        return 1;
    }
    if (type == YTM_MSG_STOP) {
        ytm_jb_reset(&d->jb);
        ytm_dsp_reset_state(&d->dsp);
        if (flags & YTM_STOP_SHUTDOWN) {
            log_msg("TCP CLIENT requested full SHUTDOWN");
            d->shutdown_req = true;
            return 0;
        }
        d->send_worker_play(false);
        return 0;
    }
    return 0;
}

bool patch_worker_config(std::uint8_t *elf, std::size_t elf_size, const YtmWorkerConfig &cfg) {
    std::size_t hits = 0, offset = 0;
    for (std::size_t i = 0; i + sizeof(cfg) <= elf_size; i += 8u) {
        std::uint64_t magic = 0;
        std::memcpy(&magic, elf + i, sizeof(magic));
        if (magic == YTM_WORKER_CFG_MAGIC) {
            std::uint32_t ver = 0;
            std::memcpy(&ver, elf + i + 8u, sizeof(ver));
            if (ver == 1u) { ++hits; offset = i; }
        }
    }
    if (hits != 1u) return false;
    std::memcpy(elf + offset, &cfg, sizeof(cfg));
    return true;
}

void init_effective_config(YtmPersistentConfig &out) {
    out = {};
    bool loaded_disk = ytm_cfg::load_file(YTM_CONFIG_FILE, out);

    YtmDaemonConfig p{};
    std::memcpy(&p, const_cast<const YtmDaemonConfig *>(&g_daemon_cfg), sizeof(p));
    bool patched = (p.magic == YTM_DAEMON_CFG_MAGIC && p.version == 2u &&
                    p.stream_port != 0u && !ytm_cfg::all_zero(p.auth_token, YTM_TOKEN_SIZE));

    bool need_save = false;
    char setup_pin[9]{};

    if (patched) {
        log_msg("Config mode: in-memory patched%s", loaded_disk ? " + merged saved prefs" : "");
        out.stream_port = p.stream_port;
        out.web_port = p.web_port ? p.web_port : YTM_DEFAULT_WEB_PORT;
        out.target_buffer_ms = p.target_buffer_ms ? p.target_buffer_ms : YTM_DEFAULT_TARGET_MS;
        out.prime_buffer_ms = p.prime_buffer_ms ? p.prime_buffer_ms : YTM_DEFAULT_PRIME_MS;
        if (out.prime_buffer_ms > out.target_buffer_ms) out.prime_buffer_ms = out.target_buffer_ms;
        std::memcpy(out.auth_token, p.auth_token, YTM_TOKEN_SIZE);
        std::snprintf(out.allowed_sender_ip, sizeof(out.allowed_sender_ip), "%s", p.allowed_sender_ip);
        if (p.web_pin[0] != '\0') {
            ytm_cfg::set_pin(out, p.web_pin);
            (void)unlink(YTM_SETUP_PIN_FILE);
            need_save = true;
        }
    } else if (loaded_disk && !ytm_cfg::all_zero(out.auth_token, YTM_TOKEN_SIZE)) {
        log_msg("Config mode: standalone %s", YTM_CONFIG_FILE);
    } else {
        log_msg("Config mode: first-run standalone");
        arc4random_buf(out.auth_token, YTM_TOKEN_SIZE);
        out.stream_port = YTM_DEFAULT_PORT;
        out.web_port = YTM_DEFAULT_WEB_PORT;
        out.target_buffer_ms = YTM_DEFAULT_TARGET_MS;
        out.prime_buffer_ms = YTM_DEFAULT_PRIME_MS;
        need_save = true;
    }

    if (out.web_auth && ytm_cfg::all_zero(out.pin_hash, sizeof(out.pin_hash))) {
        ytm_cfg::generate_setup_pin(setup_pin);
        ytm_cfg::set_pin(out, setup_pin);
        need_save = true;
    }
    if (need_save) {
        (void)ytm_cfg::save_file(YTM_CONFIG_FILE, out);
    }
    if (!out.web_auth) {
        log_msg("WARNING: Web UI authentication is DISABLED (web_auth=false in config.json)");
    }
    if (!out.tcp_auth) {
        log_msg("WARNING: TCP :9246 authentication is DISABLED (tcp_auth=false in config.json)");
    }
    if (setup_pin[0] != '\0') {
        write_setup_pin_file(setup_pin);
        log_msg("First-run setup PIN generated (written 0600 to setup-pin.txt & shown on PS5 toast)");
        notify("yt2k Web UI PIN: %s (https port %u)", setup_pin, unsigned(out.web_port));
    }
}

} // namespace

int main() {
    (void)sceKernelSetProcessName("ytm-stream.elf");
    std::signal(SIGTERM, on_signal);
    std::signal(SIGINT, on_signal);

    if (mkdir(YTM_LOG_DIR, 0777) != 0 && errno != EEXIST) {
        notify("yt2k: mkdir failed errno=%d", errno);
        return 1;
    }
    (void)chmod(YTM_LOG_DIR, 0777);

    int lock_fd = open(YTM_DAEMON_LOCK, O_CREAT | O_RDWR, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        notify("yt2k: already running (send shutdown first)");
        if (lock_fd >= 0) close(lock_fd);
        return 1;
    }

    log_open();
    log_msg("================ START yt2k v2.0 ================");

    /* Heap/BSS storage: DaemonState embeds 4x HTTPS/WS buffers (~350 KB) — never put on main() stack. */
    static DaemonState d{};
    d.start_ms = now_ms();
    init_effective_config(d.pcfg);
    ytm_cfg::load_eq_profiles(YTM_EQ_PROFILES_FILE, d.eq_profiles);
    arc4random_buf(d.ipc_key, YTM_TOKEN_SIZE);

    if (d.pcfg.allowed_sender_ip[0] != '\0') {
        in_addr a{};
        if (inet_pton(AF_INET, d.pcfg.allowed_sender_ip, &a) == 1) {
            d.has_allowed_ip = true;
            d.allowed_ip_nbo = a.s_addr;
        } else {
            log_msg("REFUSED: invalid allowed_sender_ip");
            close(lock_fd); if (g_log) std::fclose(g_log); return 1;
        }
    }

    ytm_dsp_init(&d.dsp, static_cast<float>(YTM_SAMPLE_RATE));
    d.apply_dsp_from_cfg();
    if (!ytm_jb_init(&d.jb, d.pcfg.target_buffer_ms, d.pcfg.prime_buffer_ms)) {
        log_msg("REFUSED: jitter buffer alloc failed");
        close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }

    /* Load or generate self-signed ECDSA P-256 TLS cert (0600). */
    bool cert_gen = false;
    int tls_err = 0;
    if (!d.tls.load_or_generate(YTM_TLS_CERT_FILE, YTM_TLS_KEY_FILE, &cert_gen, &tls_err)) {
        log_msg("REFUSED: TLS cert init failed err=%d", tls_err);
        notify("yt2k: TLS cert init failed (%d)", tls_err);
        ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }
    log_msg("TLS ECDSA P-256 cert %s", cert_gen ? "generated & saved (0600)" : "loaded from disk");

    std::uint16_t ipc_port = 0;
    d.ipc_listen = bind_listener(htonl(INADDR_LOOPBACK), 0u, &ipc_port);
    if (d.ipc_listen < 0) {
        d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }

    ProcIdentity shellui{};
    if (!find_shellui(shellui)) {
        log_msg("REFUSED: SceShellUI not found");
        close(d.ipc_listen); d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }
    log_msg("fw=0x%08x SceShellUI pid=%d", kernel_get_fw_version(), static_cast<int>(shellui.pid));

    std::uint32_t audioout = 0, ksys = 0, kbase = 0, libc_int = 0;
    (void)kernel_dynlib_handle(shellui.pid, "libSceAudioOut.sprx", &audioout);
    (void)kernel_dynlib_handle(shellui.pid, "libkernel_sys.sprx", &ksys);
    (void)kernel_dynlib_handle(shellui.pid, "libkernel.sprx", &kbase);
    (void)kernel_dynlib_handle(shellui.pid, "libSceLibcInternal.sprx", &libc_int);
    const std::uint32_t k_handles[] = {ksys, kbase, 0x1u, 0x2001u, libc_int};
    const std::size_t k_count = sizeof(k_handles) / sizeof(k_handles[0]);

    YtmWorkerConfig wcfg{};
    wcfg.magic = YTM_WORKER_CFG_MAGIC;
    wcfg.version = 1u;
    wcfg.ipc_port = ipc_port;
    std::memcpy(wcfg.ipc_key, d.ipc_key, YTM_TOKEN_SIZE);
    wcfg.fn_audio_out_init   = resolve_in_module(shellui.pid, audioout, "sceAudioOutInit");
    wcfg.fn_audio_out_open   = resolve_in_module(shellui.pid, audioout, "sceAudioOutOpen");
    wcfg.fn_audio_out_output = resolve_in_module(shellui.pid, audioout, "sceAudioOutOutput");
    wcfg.fn_audio_out_close  = resolve_in_module(shellui.pid, audioout, "sceAudioOutClose");
    wcfg.fn_socket     = resolve_in_handles(shellui.pid, k_handles, k_count, "socket");
    wcfg.fn_connect    = resolve_in_handles(shellui.pid, k_handles, k_count, "connect");
    wcfg.fn_send       = resolve_in_handles(shellui.pid, k_handles, k_count, "send");
    wcfg.fn_recv       = resolve_in_handles(shellui.pid, k_handles, k_count, "recv");
    wcfg.fn_poll       = resolve_in_handles(shellui.pid, k_handles, k_count, "poll");
    wcfg.fn_setsockopt = resolve_in_handles(shellui.pid, k_handles, k_count, "setsockopt");
    wcfg.fn_getsockopt = resolve_in_handles(shellui.pid, k_handles, k_count, "getsockopt");
    wcfg.fn_fcntl      = resolve_in_handles(shellui.pid, k_handles, k_count, "fcntl");
    wcfg.fn_close      = resolve_in_handles(shellui.pid, k_handles, k_count, "close");
    wcfg.fn_error      = resolve_in_handles(shellui.pid, k_handles, k_count, "__error");
    wcfg.fn_usleep     = resolve_in_handles(shellui.pid, k_handles, k_count, "sceKernelUsleep");

    if (!wcfg.fn_audio_out_init || !wcfg.fn_audio_out_open ||
        !wcfg.fn_audio_out_output || !wcfg.fn_audio_out_close ||
        !wcfg.fn_socket || !wcfg.fn_connect || !wcfg.fn_send ||
        !wcfg.fn_recv || !wcfg.fn_poll || !wcfg.fn_setsockopt ||
        !wcfg.fn_getsockopt || !wcfg.fn_close) {
        log_msg("REFUSED: missing SceShellUI symbols");
        close(d.ipc_listen); d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }

    auto *worker_elf = static_cast<std::uint8_t *>(std::malloc(ytm_worker_elf_size));
    if (!worker_elf) {
        close(d.ipc_listen); d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }
    std::memcpy(worker_elf, ytm_worker_elf, ytm_worker_elf_size);
    if (!patch_worker_config(worker_elf, ytm_worker_elf_size, wcfg)) {
        std::free(worker_elf); close(d.ipc_listen); d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }
    const auto inj = common_fps::ps5::inject_shellui_stable(
        shellui.pid, worker_elf, ytm_worker_elf_size,
        common_fps::ps5::StableInjectionMode::StartRendererThread, shellui.epoch);
    std::free(worker_elf);
    log_msg("INJECT stage=%s pthread_ok=%d regs_ok=%d detached=%d auth_restored=%d",
            common_fps::ps5::stable_injection_stage_name(inj.stage),
            int(inj.pthread_create_ok), int(inj.registers_restored), int(inj.detached), int(inj.auth_restored));
    if (!inj.pthread_create_ok) {
        close(d.ipc_listen); d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }

    std::uint64_t w_deadline = now_ms() + 5000ULL;
    while (!d.w_authed && now_ms() < w_deadline && !g_sig_stop) {
        pollfd pfds[2]{}; nfds_t nf = 0;
        pfds[nf++] = {d.ipc_listen, POLLIN, 0};
        if (d.w_fd >= 0) pfds[nf++] = {d.w_fd, static_cast<short>(POLLIN | (d.w_tx.len ? POLLOUT : 0)), 0};
        if (poll(pfds, nf, 50) < 0) continue;
        if (pfds[0].revents & POLLIN) {
            sockaddr_in peer{}; socklen_t plen = sizeof(peer);
            int fd = accept(d.ipc_listen, reinterpret_cast<sockaddr *>(&peer), &plen);
            if (fd >= 0) {
                if (d.w_fd >= 0 || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) close(fd);
                else { prep_socket(fd); d.w_fd = fd; d.w_accept_ms = now_ms(); ytm_parser_reset(&d.w_parser); }
            }
        }
        if (d.w_fd >= 0 && nf > 1) {
            std::uint8_t buf[1024];
            ssize_t n = recv(d.w_fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0 && !ytm_parser_feed(&d.w_parser, buf, static_cast<std::size_t>(n), on_worker_frame, &d))
                d.drop_worker("bad hello");
            else if (n == 0 || (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR))
                d.drop_worker("EOF");
            if (d.w_fd >= 0 && !d.w_tx.flush(d.w_fd)) d.drop_worker("flush fail");
        }
    }
    if (!d.w_authed) {
        log_msg("REFUSED: worker loopback timeout");
        d.drop_worker("timeout"); close(d.ipc_listen); d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }
    close(d.ipc_listen); d.ipc_listen = -1;

    d.ext_listen = bind_listener(htonl(INADDR_ANY), d.pcfg.stream_port, nullptr);
    d.web_listen = bind_listener(htonl(INADDR_ANY), d.pcfg.web_port, nullptr);
    if (d.ext_listen < 0 || d.web_listen < 0) {
        log_msg("REFUSED: listener bind failed ext=%d web=%d errno=%d", d.ext_listen, d.web_listen, errno);
        std::uint8_t hdr[YTM_HEADER_SIZE]; ytm_put_header(hdr, YTM_WMSG_QUIT, 0u, 0u);
        (void)send_all_blocking(d.w_fd, hdr, sizeof(hdr), 500);
        if (d.ext_listen >= 0) close(d.ext_listen);
        if (d.web_listen >= 0) close(d.web_listen);
        d.drop_worker("bind fail"); d.tls.free_all(); ytm_jb_free(&d.jb); close(lock_fd); if (g_log) std::fclose(g_log); return 1;
    }

    YtmWebCallbacks wcb{};
    wcb.ctx = &d;
    wcb.fill_status_json = web_fill_status;
    wcb.set_audio = web_set_audio;
    wcb.fill_profiles_json = web_fill_profiles;
    wcb.update_eq_profile = web_update_eq_profile;
    wcb.set_latency = web_set_latency;
    wcb.control = web_control;
    wcb.update_settings = web_update_settings;
    wcb.ws_claim = web_ws_claim;
    wcb.ws_release = web_ws_release;
    wcb.ws_pcm = web_ws_pcm;
    wcb.ws_control = web_ws_control;
    wcb.auth_required = web_auth_required;
    wcb.verify_pin = web_verify_pin;
    wcb.verify_bearer = web_verify_bearer;
    wcb.on_pin_login_success = web_on_login;
    wcb.log = web_log;
    d.web.init(d.web_listen, &d.tls, wcb);

    log_msg("READY TCP=:%u HTTPS/WSS=:%u target=%ums prime=%ums",
            unsigned(d.pcfg.stream_port), unsigned(d.pcfg.web_port),
            unsigned(d.pcfg.target_buffer_ms), unsigned(d.pcfg.prime_buffer_ms));
    notify("yt2k v2 ready | TCP :%u | HTTPS :%u", unsigned(d.pcfg.stream_port), unsigned(d.pcfg.web_port));

    d.last_rate_ms = d.last_stats_ms = d.last_meter_ms = now_ms();
    std::uint8_t pcm_tmp[YTM_WORKER_MAX_CHUNK * YTM_BYTES_PER_FRAME];

    while (!g_sig_stop && !d.shutdown_req && d.w_fd >= 0) {
        pollfd pfds[9]{};
        nfds_t nf = 0;
        int idx_ext = -1, idx_web = -1, idx_w = -1, idx_c = -1, idx_p = -1;
        int idx_wc[YTM_WEB_MAX_CLIENTS];
        for (int i = 0; i < YTM_WEB_MAX_CLIENTS; ++i) idx_wc[i] = -1;

        pfds[nf] = {d.ext_listen, POLLIN, 0}; idx_ext = int(nf++);
        pfds[nf] = {d.web_listen, POLLIN, 0}; idx_web = int(nf++);
        if (d.w_fd >= 0) { pfds[nf] = {d.w_fd, static_cast<short>(POLLIN | (d.w_tx.len ? POLLOUT : 0)), 0}; idx_w = int(nf++); }
        if (d.c_fd >= 0) { pfds[nf] = {d.c_fd, static_cast<short>(POLLIN | (d.c_tx.len ? POLLOUT : 0)), 0}; idx_c = int(nf++); }
        if (d.pending_fd >= 0) { pfds[nf] = {d.pending_fd, POLLIN, 0}; idx_p = int(nf++); }
        for (int i = 0; i < YTM_WEB_MAX_CLIENTS; ++i) {
            if (d.web.conns[i].fd >= 0) {
                short ev = POLLIN;
                if (d.web.conns[i].tx_off < d.web.conns[i].tx_len ||
                    (d.web.conns[i].sniffed && !d.web.conns[i].is_plain_http && !d.web.conns[i].handshake_done)) ev |= POLLOUT;
                pfds[nf] = {d.web.conns[i].fd, ev, 0};
                idx_wc[i] = int(nf++);
            }
        }

        if (poll(pfds, nf, 10) < 0) {
            if (errno == EINTR) continue;
            break;
        }
        std::uint64_t tnow = now_ms();

        if (pfds[idx_ext].revents & POLLIN) {
            sockaddr_in peer{}; socklen_t plen = sizeof(peer);
            int fd = accept(d.ext_listen, reinterpret_cast<sockaddr *>(&peer), &plen);
            if (fd >= 0) {
                if (d.has_allowed_ip && peer.sin_addr.s_addr != d.allowed_ip_nbo) close(fd);
                else if (d.pending_fd >= 0) { d.send_ack_to(fd, YTM_ACK_BUSY); close(fd); }
                else {
                    prep_socket(fd);
                    d.pending_fd = fd;
                    d.pending_accept_ms = tnow;
                    inet_ntop(AF_INET, &peer.sin_addr, d.pending_ip, sizeof(d.pending_ip));
                    ytm_parser_reset(&d.pending_parser);
                }
            }
        }
        if (pfds[idx_web].revents & POLLIN) {
            d.web.accept_new(tnow);
        }
        for (int i = 0; i < YTM_WEB_MAX_CLIENTS; ++i) {
            if (idx_wc[i] >= 0) d.web.drive_slot(i, tnow);
        }

        if (idx_p >= 0 && d.pending_fd >= 0) {
            if (pfds[idx_p].revents & (POLLERR | POLLHUP | POLLNVAL)) d.drop_pending("hangup");
            else if (pfds[idx_p].revents & POLLIN) {
                std::uint8_t buf[512];
                ssize_t n = recv(d.pending_fd, buf, sizeof(buf), MSG_DONTWAIT);
                if (n > 0) {
                    if (ytm_parser_feed(&d.pending_parser, buf, static_cast<std::size_t>(n), on_pending_frame, &d) == 0)
                        d.drop_pending("rejected");
                } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) d.drop_pending("EOF");
            }
        }

        if (idx_w >= 0 && d.w_fd >= 0) {
            if (pfds[idx_w].revents & (POLLERR | POLLHUP | POLLNVAL)) { d.drop_worker("hangup"); break; }
            if (pfds[idx_w].revents & POLLIN) {
                std::uint8_t buf[2048];
                for (unsigned b = 0; b < 8u && d.w_fd >= 0; ++b) {
                    ssize_t n = recv(d.w_fd, buf, sizeof(buf), MSG_DONTWAIT);
                    if (n > 0) {
                        if (!ytm_parser_feed(&d.w_parser, buf, static_cast<std::size_t>(n), on_worker_frame, &d)) { d.drop_worker("proto err"); break; }
                    } else if (n == 0) { d.drop_worker("EOF"); break; }
                    else if (errno == EINTR) continue;
                    else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                    else { d.drop_worker("recv err"); break; }
                }
            }
            if (d.w_fd >= 0 && !d.w_tx.flush(d.w_fd)) { d.drop_worker("tx err"); break; }
        }

        if (idx_c >= 0 && d.c_fd >= 0) {
            if (pfds[idx_c].revents & (POLLERR | POLLHUP | POLLNVAL)) d.drop_client("hangup");
            else {
                if (pfds[idx_c].revents & POLLIN) {
                    std::uint8_t buf[8192];
                    for (unsigned b = 0; b < 8u && d.c_fd >= 0; ++b) {
                        ssize_t n = recv(d.c_fd, buf, sizeof(buf), MSG_DONTWAIT);
                        if (n > 0) {
                            if (!ytm_parser_feed(&d.c_parser, buf, static_cast<std::size_t>(n), on_client_frame, &d)) {
                                if (!d.c_tx.flush(d.c_fd)) {}
                                d.drop_client(d.shutdown_req ? "shutdown" : "frame close");
                                break;
                            }
                        } else if (n == 0) { d.drop_client("EOF"); break; }
                        else if (errno == EINTR) continue;
                        else if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        else { d.drop_client("recv err"); break; }
                    }
                }
                if (d.c_fd >= 0 && !d.c_tx.flush(d.c_fd)) d.drop_client("tx err");
            }
        }

        tnow = now_ms();
        if (d.pending_fd >= 0 && tnow > d.pending_accept_ms && tnow - d.pending_accept_ms > 3000ULL)
            d.drop_pending("HELLO timeout");
        if (d.c_fd >= 0 && d.c_authed && tnow > d.c_last_rx_ms && tnow - d.c_last_rx_ms > 5000ULL)
            d.drop_client("keepalive timeout (>5s)");
        if (!d.has_active_sender() && d.w_play_on && d.jb.count == 0u && !d.jb.primed)
            d.send_worker_play(false);

        if (d.w_authed && d.w_play_on && d.w_fd >= 0) {
            for (unsigned burst = 0; burst < 4u && d.w_queued_frames < YTM_WORKER_TARGET_FRAMES; ++burst) {
                std::uint32_t room = YTM_WORKER_TARGET_FRAMES - d.w_queued_frames;
                std::uint32_t want = room < YTM_WORKER_MAX_CHUNK ? room : YTM_WORKER_MAX_CHUNK;
                std::uint32_t got = ytm_jb_pop(&d.jb, pcm_tmp, want);
                if (got == 0u) break;
                ytm_dsp_process_s16le(&d.dsp, pcm_tmp, got);
                if (!d.w_tx.queue(d.w_fd, YTM_WMSG_PCM, 0u, pcm_tmp, got * YTM_BYTES_PER_FRAME)) {
                    d.drop_worker("pcm send err");
                    break;
                }
                d.w_queued_frames += got;
            }
        }

        if (tnow - d.last_meter_ms >= 100ULL) {
            d.last_meter_ms = tnow;
            d.last_meter = ytm_dsp_take_meter(&d.dsp);
        }
        if (d.w_authed && d.w_fd >= 0 && tnow - d.last_rate_ms >= 200ULL) {
            d.last_rate_ms = tnow;
            std::uint32_t step = ytm_jb_update_rate(&d.jb, d.w_queued_frames);
            std::uint8_t rp[4]; ytm_put_u32(rp, step);
            (void)d.w_tx.queue(d.w_fd, YTM_WMSG_RATE, 0u, rp, sizeof(rp));
        }
        if (tnow - d.last_stats_ms >= 5000ULL) {
            d.last_stats_ms = tnow;
            d.send_stats();
        }
    }

    log_msg("SHUTDOWN starting");
    d.drop_pending("exit");
    d.drop_any_sender("exit");
    d.web.shutdown_all();
    d.tls.free_all();
    if (d.w_fd >= 0) {
        std::uint8_t hdr[YTM_HEADER_SIZE]; ytm_put_header(hdr, YTM_WMSG_QUIT, 0u, 0u);
        (void)send_all_blocking(d.w_fd, hdr, sizeof(hdr), 500);
        pollfd pfd{d.w_fd, POLLIN, 0}; (void)poll(&pfd, 1, 500);
        d.drop_worker("clean shutdown");
    }
    if (d.ext_listen >= 0) close(d.ext_listen);
    if (d.ipc_listen >= 0) close(d.ipc_listen);
    ytm_jb_free(&d.jb);
    notify("yt2k stopped cleanly");
    log_msg("SHUTDOWN complete exit=0");
    if (g_log) std::fclose(g_log);
    close(lock_fd);
    return 0;
}
