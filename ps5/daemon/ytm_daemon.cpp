/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * External PS5 streaming receiver daemon (ytm-stream.elf, Phase 4).
 *
 * - Owns external TCP listener (default :9246), auth token validation,
 *   optional source-IP allowlist, 4000 ms jitter buffer, drift controller,
 *   RESET/STOP state machine, and telemetry.
 * - Injects the minimal loopback-only ytm_worker.elf into SceShellUI using
 *   the GPL-3.0-or-later shellui-loader (no Mono, no UI hooks, no /data access
 *   inside SceShellUI).
 * - DaemonConfig is patched in-memory by tools/deploy_stream.py so zero secrets
 *   or IPs are baked into build artifacts or committed files.
 */

#include "../protocol/ytm_proto.h"
#include "../protocol/jitter_buffer.h"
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

/* Patched in-memory by tools/deploy_stream.py from config.local.json. */
extern "C" __attribute__((used, section(".data")))
volatile struct YtmDaemonConfig g_daemon_cfg = {
    YTM_DAEMON_CFG_MAGIC,
    1u,
    YTM_DEFAULT_PORT,
    0u,
    YTM_DEFAULT_TARGET_MS,
    YTM_DEFAULT_PRIME_MS,
    {0},
    "",
};

namespace {

struct NotifyRequest {
    char unused[45];
    char message[3075];
};

FILE *g_log = nullptr;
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

void log_msg(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    std::fprintf(stderr, "[ytm-stream] %s\n", buf);
    std::fflush(stderr);
    if (g_log) {
        std::fprintf(g_log, "[ytm-stream ms=%llu] %s\n",
                     static_cast<unsigned long long>(now_ms()), buf);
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

struct ProcIdentity {
    pid_t pid = -1;
    std::uint64_t epoch = 0;
};

bool find_shellui(ProcIdentity &out) {
    out = {};
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PROC, 0};
    std::size_t size = 0;
    if (sysctl(mib, 4, nullptr, &size, nullptr, 0) != 0 || size == 0 || size > 16u * 1024u * 1024u) {
        return false;
    }
    size += size / 4u;
    auto *data = static_cast<unsigned char *>(std::malloc(size));
    if (!data) return false;
    unsigned matches = 0;
    if (sysctl(mib, 4, data, &size, nullptr, 0) == 0) {
        for (std::size_t at = 0; at + sizeof(kinfo_proc) <= size;) {
            const auto *p = reinterpret_cast<const kinfo_proc *>(data + at);
            if (p->ki_structsize < static_cast<int>(sizeof(kinfo_proc)) ||
                static_cast<std::size_t>(p->ki_structsize) > size - at) {
                break;
            }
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
    if (fl >= 0 && fcntl(fd, F_SETFL, fl | O_NONBLOCK) == 0) {
        return true;
    }
    int one = 1;
    return setsockopt(fd, SOL_SOCKET, 0x1200 /* SO_NBIO */, &one, sizeof(one)) == 0;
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
    if (bind(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) != 0 || listen(fd, 2) != 0) {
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
        if (n > 0) {
            p += static_cast<std::size_t>(n);
            len -= static_cast<std::size_t>(n);
            continue;
        }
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
        if (plen > 0 && payload) {
            std::memcpy(data + len + YTM_HEADER_SIZE, payload, plen);
        }
        len += YTM_HEADER_SIZE + plen;
        return flush(fd);
    }
};

struct DaemonState {
    int ipc_listen = -1;
    int ext_listen = -1;
    int w_fd = -1;
    int c_fd = -1;

    std::uint8_t ipc_key[YTM_TOKEN_SIZE]{};
    std::uint8_t auth_token[YTM_TOKEN_SIZE]{};
    bool has_allowed_ip = false;
    std::uint32_t allowed_ip_nbo = 0;

    bool w_authed = false;
    bool c_authed = false;
    bool w_play_on = false;
    bool shutdown_req = false;

    std::uint64_t w_accept_ms = 0;
    std::uint64_t c_accept_ms = 0;
    std::uint64_t c_last_rx_ms = 0;
    std::uint64_t last_rate_ms = 0;
    std::uint64_t last_stats_ms = 0;

    /* Latest worker status */
    std::uint32_t w_audio_state = 0;
    std::uint32_t w_queued_frames = 0;
    std::uint32_t w_underruns = 0;
    std::uint32_t w_overflows = 0;
    std::uint32_t w_ratio_q16 = 65536u;
    std::uint32_t w_last_audio_rc = 0;
    std::uint32_t w_audio_errors = 0;
    std::uint32_t w_grains = 0;

    ytm_parser w_parser{};
    ytm_parser c_parser{};
    TxBuf w_tx{};
    TxBuf c_tx{};
    ytm_jitter_buf jb{};

    void drop_client(const char *reason) {
        if (c_fd >= 0) {
            log_msg("CLIENT closed: %s", reason);
            close(c_fd);
            c_fd = -1;
        }
        c_authed = false;
        c_tx.len = 0;
        ytm_parser_reset(&c_parser);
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

    void send_ext_ack(std::uint16_t status) {
        std::uint8_t p[8];
        ytm_put_u16(p + 0, YTM_PROTO_VERSION);
        ytm_put_u16(p + 2, status);
        ytm_put_u32(p + 4, reported_worker_state());
        (void)c_tx.queue(c_fd, YTM_MSG_ACK, 0u, p, sizeof(p));
    }

    void send_worker_play(bool enable) {
        if (!w_authed || w_fd < 0) return;
        w_play_on = enable;
        (void)w_tx.queue(w_fd, YTM_WMSG_PLAY, enable ? YTM_PLAY_ENABLE : 0u, nullptr, 0u);
    }

    void send_stats() {
        std::uint32_t q_ms = (jb.count * 1000u) / YTM_SAMPLE_RATE;
        std::uint32_t total_underruns = jb.underruns + w_underruns;
        std::uint32_t total_overflows = jb.overflows + w_overflows;

        log_msg("STATS q_ms=%u w_q=%u underruns=%u(d=%u,w=%u) overflows=%u(d=%u,w=%u) "
                "slipped=%u ratio_q16=%u w_state=%u w_rc=0x%x w_err=%u grains=%u",
                q_ms, w_queued_frames,
                total_underruns, jb.underruns, w_underruns,
                total_overflows, jb.overflows, w_overflows,
                jb.slipped_frames, jb.step_q16,
                reported_worker_state(), w_last_audio_rc, w_audio_errors, w_grains);

        if (c_authed && c_fd >= 0) {
            std::uint8_t p[40];
            ytm_put_u32(p + 0,  q_ms);
            ytm_put_u32(p + 4,  w_queued_frames);
            ytm_put_u32(p + 8,  total_underruns);
            ytm_put_u32(p + 12, total_overflows);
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

int on_client_frame(void *ctx, std::uint8_t type, std::uint16_t flags,
                    const std::uint8_t *payload, std::uint32_t len) {
    auto *d = static_cast<DaemonState *>(ctx);
    d->c_last_rx_ms = now_ms();

    if (!d->c_authed) {
        if (type != YTM_MSG_HELLO || len != 12u + YTM_TOKEN_SIZE) {
            d->send_ext_ack(YTM_ACK_BAD_VER);
            return 0;
        }
        std::uint16_t ver = ytm_get_u16(payload + 0);
        std::uint16_t ch  = ytm_get_u16(payload + 2);
        std::uint32_t sr  = ytm_get_u32(payload + 4);
        std::uint32_t fmt = ytm_get_u32(payload + 8);
        if (ver != YTM_PROTO_VERSION) {
            d->send_ext_ack(YTM_ACK_BAD_VER);
            return 0;
        }
        if (ch != YTM_CHANNELS || sr != YTM_SAMPLE_RATE || fmt != YTM_FMT_S16LE) {
            d->send_ext_ack(YTM_ACK_BAD_FMT);
            return 0;
        }
        if (!ytm_const_eq(payload + 12, d->auth_token, YTM_TOKEN_SIZE)) {
            log_msg("CLIENT rejected: bad token");
            d->send_ext_ack(YTM_ACK_BAD_TOKEN);
            (void)d->c_tx.flush(d->c_fd);
            return 0;
        }
        d->c_authed = true;
        ytm_jb_reset(&d->jb);
        if (d->w_authed) {
            (void)d->w_tx.queue(d->w_fd, YTM_WMSG_RESET, 0u, nullptr, 0u);
            d->send_worker_play(true);
        }
        d->send_ext_ack(YTM_ACK_OK);
        log_msg("CLIENT authenticated (48kHz stereo S16LE)");
        return 1;
    }

    if (type == YTM_MSG_PCM) {
        if ((len & 3u) != 0u) return 0;
        if (!d->w_play_on && d->w_authed) {
            d->send_worker_play(true);
        }
        ytm_jb_push(&d->jb, payload, len);
        return 1;
    }
    if (type == YTM_MSG_PING) {
        return d->c_tx.queue(d->c_fd, YTM_MSG_PONG, 0u, payload, len) ? 1 : 0;
    }
    if (type == YTM_MSG_RESET) {
        log_msg("CLIENT requested RESET");
        ytm_jb_reset(&d->jb);
        if (d->w_authed) {
            (void)d->w_tx.queue(d->w_fd, YTM_WMSG_RESET, 0u, nullptr, 0u);
        }
        return 1;
    }
    if (type == YTM_MSG_STOP) {
        ytm_jb_reset(&d->jb);
        if (flags & YTM_STOP_SHUTDOWN) {
            log_msg("CLIENT requested full SHUTDOWN");
            d->shutdown_req = true;
            return 0;
        }
        log_msg("CLIENT requested STOP (staying alive)");
        d->send_worker_play(false);
        return 0;
    }
    return 0;
}

bool patch_worker_config(std::uint8_t *elf, std::size_t elf_size, const YtmWorkerConfig &cfg) {
    std::size_t hits = 0;
    std::size_t offset = 0;
    for (std::size_t i = 0; i + sizeof(cfg) <= elf_size; i += 8u) {
        std::uint64_t magic = 0;
        std::memcpy(&magic, elf + i, sizeof(magic));
        if (magic == YTM_WORKER_CFG_MAGIC) {
            std::uint32_t ver = 0;
            std::memcpy(&ver, elf + i + 8u, sizeof(ver));
            if (ver == 1u) {
                ++hits;
                offset = i;
            }
        }
    }
    if (hits != 1u) {
        log_msg("ERROR expected 1 YtmWorkerConfig marker, found %zu", hits);
        return false;
    }
    std::memcpy(elf + offset, &cfg, sizeof(cfg));
    return true;
}

bool token_is_all_zero(const std::uint8_t tok[YTM_TOKEN_SIZE]) {
    std::uint8_t acc = 0;
    for (std::size_t i = 0; i < YTM_TOKEN_SIZE; ++i) acc |= tok[i];
    return acc == 0;
}

} // namespace

int main() {
    (void)sceKernelSetProcessName("ytm-stream.elf");
    std::signal(SIGTERM, on_signal);
    std::signal(SIGINT, on_signal);

    if (mkdir(YTM_LOG_DIR, 0777) != 0 && errno != EEXIST) {
        notify("ytm-stream: mkdir failed errno=%d", errno);
        return 1;
    }
    (void)chmod(YTM_LOG_DIR, 0777);

    int lock_fd = open(YTM_DAEMON_LOCK, O_CREAT | O_RDWR, 0600);
    if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        notify("ytm-stream: already running (send shutdown first)");
        if (lock_fd >= 0) close(lock_fd);
        return 1;
    }

    g_log = std::fopen(YTM_DAEMON_LOG, "a");
    log_msg("================ START ytm-stream ================");

    /* Snapshot patched config. */
    YtmDaemonConfig dcfg{};
    std::memcpy(&dcfg, const_cast<const YtmDaemonConfig *>(&g_daemon_cfg), sizeof(dcfg));
    if (dcfg.magic != YTM_DAEMON_CFG_MAGIC || dcfg.version != 1u ||
        dcfg.stream_port == 0u || token_is_all_zero(dcfg.auth_token)) {
        log_msg("REFUSED: DaemonConfig not patched (deploy via tools/deploy_stream.py)");
        notify("ytm-stream: missing patched config");
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    DaemonState d{};
    std::memcpy(d.auth_token, dcfg.auth_token, YTM_TOKEN_SIZE);
    arc4random_buf(d.ipc_key, YTM_TOKEN_SIZE);

    if (dcfg.allowed_sender_ip[0] != '\0') {
        in_addr a{};
        if (inet_pton(AF_INET, dcfg.allowed_sender_ip, &a) == 1) {
            d.has_allowed_ip = true;
            d.allowed_ip_nbo = a.s_addr;
            log_msg("Source IP allowlist enabled");
        } else {
            log_msg("REFUSED: invalid allowed_sender_ip in config");
            close(lock_fd);
            if (g_log) std::fclose(g_log);
            return 1;
        }
    }

    if (!ytm_jb_init(&d.jb, dcfg.target_buffer_ms, dcfg.prime_buffer_ms)) {
        log_msg("REFUSED: jitter buffer allocation failed");
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    std::uint16_t ipc_port = 0;
    d.ipc_listen = bind_listener(htonl(INADDR_LOOPBACK), 0u, &ipc_port);
    if (d.ipc_listen < 0) {
        log_msg("REFUSED: loopback IPC bind failed errno=%d", errno);
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }
    log_msg("Loopback IPC listening on 127.0.0.1:%u", ipc_port);

    ProcIdentity shellui{};
    if (!find_shellui(shellui)) {
        log_msg("REFUSED: unique SceShellUI not found");
        close(d.ipc_listen);
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }
    log_msg("fw=0x%08x SceShellUI pid=%d epoch=%llu",
            kernel_get_fw_version(),
            static_cast<int>(shellui.pid),
            static_cast<unsigned long long>(shellui.epoch));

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

    log_msg("Resolved AudioOut=%d%d%d%d Net=%d%d%d%d%d%d%d%d%d%d",
            wcfg.fn_audio_out_init != 0, wcfg.fn_audio_out_open != 0,
            wcfg.fn_audio_out_output != 0, wcfg.fn_audio_out_close != 0,
            wcfg.fn_socket != 0, wcfg.fn_connect != 0, wcfg.fn_send != 0,
            wcfg.fn_recv != 0, wcfg.fn_poll != 0, wcfg.fn_setsockopt != 0,
            wcfg.fn_getsockopt != 0, wcfg.fn_fcntl != 0, wcfg.fn_close != 0,
            wcfg.fn_error != 0);

    if (!wcfg.fn_audio_out_init || !wcfg.fn_audio_out_open ||
        !wcfg.fn_audio_out_output || !wcfg.fn_audio_out_close ||
        !wcfg.fn_socket || !wcfg.fn_connect || !wcfg.fn_send ||
        !wcfg.fn_recv || !wcfg.fn_poll || !wcfg.fn_setsockopt ||
        !wcfg.fn_getsockopt || !wcfg.fn_close) {
        log_msg("REFUSED: missing required symbol(s) inside SceShellUI");
        notify("ytm-stream: missing symbols in SceShellUI");
        close(d.ipc_listen);
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    auto *worker_elf = static_cast<std::uint8_t *>(std::malloc(ytm_worker_elf_size));
    if (!worker_elf) {
        close(d.ipc_listen);
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }
    std::memcpy(worker_elf, ytm_worker_elf, ytm_worker_elf_size);
    if (!patch_worker_config(worker_elf, ytm_worker_elf_size, wcfg)) {
        std::free(worker_elf);
        close(d.ipc_listen);
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    const auto inj = common_fps::ps5::inject_shellui_stable(
        shellui.pid, worker_elf, ytm_worker_elf_size,
        common_fps::ps5::StableInjectionMode::StartRendererThread, shellui.epoch);
    std::free(worker_elf);

    log_msg("INJECT stage=%s pthread_ok=%d pthread_rc=%d regs_ok=%d detached=%d auth_restored=%d",
            common_fps::ps5::stable_injection_stage_name(inj.stage),
            int(inj.pthread_create_ok), inj.pthread_create_rc,
            int(inj.registers_restored), int(inj.detached), int(inj.auth_restored));

    if (!inj.pthread_create_ok) {
        notify("ytm-stream FAILED inject stage=%s", common_fps::ps5::stable_injection_stage_name(inj.stage));
        close(d.ipc_listen);
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    /* Wait up to 5 s for worker to connect & authenticate on loopback. */
    std::uint64_t w_deadline = now_ms() + 5000ULL;
    while (!d.w_authed && now_ms() < w_deadline && !g_sig_stop) {
        pollfd pfds[2]{};
        nfds_t nf = 0;
        pfds[nf++] = {d.ipc_listen, POLLIN, 0};
        if (d.w_fd >= 0) pfds[nf++] = {d.w_fd, static_cast<short>(POLLIN | (d.w_tx.len ? POLLOUT : 0)), 0};
        int ready = poll(pfds, nf, 50);
        if (ready < 0) continue;
        if (pfds[0].revents & POLLIN) {
            sockaddr_in peer{};
            socklen_t plen = sizeof(peer);
            int fd = accept(d.ipc_listen, reinterpret_cast<sockaddr *>(&peer), &plen);
            if (fd >= 0) {
                if (d.w_fd >= 0 || peer.sin_addr.s_addr != htonl(INADDR_LOOPBACK)) {
                    close(fd);
                } else {
                    prep_socket(fd);
                    d.w_fd = fd;
                    d.w_accept_ms = now_ms();
                    ytm_parser_reset(&d.w_parser);
                }
            }
        }
        if (d.w_fd >= 0 && nf > 1) {
            std::uint8_t buf[1024];
            ssize_t n = recv(d.w_fd, buf, sizeof(buf), MSG_DONTWAIT);
            if (n > 0) {
                if (!ytm_parser_feed(&d.w_parser, buf, static_cast<std::size_t>(n), on_worker_frame, &d)) {
                    d.drop_worker("bad hello");
                }
            } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
                d.drop_worker("connect EOF");
            }
            if (d.w_fd >= 0 && !d.w_tx.flush(d.w_fd)) {
                d.drop_worker("flush fail");
            }
        }
    }

    if (!d.w_authed) {
        log_msg("REFUSED: worker failed to connect/auth on loopback within 5s");
        notify("ytm-stream: worker loopback timeout");
        d.drop_worker("timeout");
        close(d.ipc_listen);
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    /* No more loopback connections allowed after the single worker connected. */
    close(d.ipc_listen);
    d.ipc_listen = -1;

    d.ext_listen = bind_listener(htonl(INADDR_ANY), dcfg.stream_port, nullptr);
    if (d.ext_listen < 0) {
        log_msg("REFUSED: bind external port %u failed errno=%d", dcfg.stream_port, errno);
        notify("ytm-stream: port %u bind failed", dcfg.stream_port);
        std::uint8_t hdr[YTM_HEADER_SIZE];
        ytm_put_header(hdr, YTM_WMSG_QUIT, 0u, 0u);
        (void)send_all_blocking(d.w_fd, hdr, sizeof(hdr), 500);
        d.drop_worker("bind fail");
        ytm_jb_free(&d.jb);
        close(lock_fd);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    log_msg("READY listening on port %u (target=%ums prime=%ums)",
            dcfg.stream_port, dcfg.target_buffer_ms, dcfg.prime_buffer_ms);
    notify("ytm-stream ready on port %u", dcfg.stream_port);

    d.last_rate_ms = now_ms();
    d.last_stats_ms = now_ms();
    std::uint8_t pcm_tmp[YTM_WORKER_MAX_CHUNK * YTM_BYTES_PER_FRAME];

    while (!g_sig_stop && !d.shutdown_req && d.w_fd >= 0) {
        pollfd pfds[3]{};
        int idx_ext = 0, idx_w = -1, idx_c = -1;
        nfds_t nf = 0;

        pfds[nf] = {d.ext_listen, POLLIN, 0};
        idx_ext = static_cast<int>(nf++);
        if (d.w_fd >= 0) {
            pfds[nf] = {d.w_fd, static_cast<short>(POLLIN | (d.w_tx.len ? POLLOUT : 0)), 0};
            idx_w = static_cast<int>(nf++);
        }
        if (d.c_fd >= 0) {
            pfds[nf] = {d.c_fd, static_cast<short>(POLLIN | (d.c_tx.len ? POLLOUT : 0)), 0};
            idx_c = static_cast<int>(nf++);
        }

        int ready = poll(pfds, nf, 10);
        std::uint64_t tnow = now_ms();
        if (ready < 0) {
            if (errno == EINTR) continue;
            log_msg("poll err errno=%d", errno);
            break;
        }

        /* Accept external client. */
        if (pfds[idx_ext].revents & POLLIN) {
            sockaddr_in peer{};
            socklen_t plen = sizeof(peer);
            int fd = accept(d.ext_listen, reinterpret_cast<sockaddr *>(&peer), &plen);
            if (fd >= 0) {
                if (d.has_allowed_ip && peer.sin_addr.s_addr != d.allowed_ip_nbo) {
                    log_msg("CLIENT rejected: IP not in allowlist");
                    close(fd);
                } else if (d.c_fd >= 0) {
                    /* Single active client slot. */
                    std::uint8_t busy[YTM_HEADER_SIZE + 8];
                    ytm_put_header(busy, YTM_MSG_ACK, 0u, 8u);
                    ytm_put_u16(busy + 8, YTM_PROTO_VERSION);
                    ytm_put_u16(busy + 10, YTM_ACK_BUSY);
                    ytm_put_u32(busy + 12, d.reported_worker_state());
                    (void)send(fd, busy, sizeof(busy), MSG_DONTWAIT);
                    close(fd);
                } else {
                    prep_socket(fd);
                    d.c_fd = fd;
                    d.c_authed = false;
                    d.c_accept_ms = tnow;
                    d.c_last_rx_ms = tnow;
                    d.c_tx.len = 0;
                    ytm_parser_reset(&d.c_parser);
                    log_msg("CLIENT connected (awaiting HELLO)");
                }
            }
        }

        /* Read worker loopback frames. */
        if (idx_w >= 0 && d.w_fd >= 0) {
            if (pfds[idx_w].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                d.drop_worker("poll hangup");
                break;
            }
            if (pfds[idx_w].revents & POLLIN) {
                std::uint8_t buf[2048];
                for (unsigned b = 0; b < 8u && d.w_fd >= 0; ++b) {
                    ssize_t n = recv(d.w_fd, buf, sizeof(buf), MSG_DONTWAIT);
                    if (n > 0) {
                        if (!ytm_parser_feed(&d.w_parser, buf, static_cast<std::size_t>(n), on_worker_frame, &d)) {
                            d.drop_worker("protocol error");
                            break;
                        }
                    } else if (n == 0) {
                        d.drop_worker("EOF");
                        break;
                    } else if (errno == EINTR) {
                        continue;
                    } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                        break;
                    } else {
                        d.drop_worker("recv error");
                        break;
                    }
                }
            }
            if (d.w_fd >= 0 && !d.w_tx.flush(d.w_fd)) {
                d.drop_worker("tx flush error");
                break;
            }
        }

        /* Read external client frames. */
        if (idx_c >= 0 && d.c_fd >= 0) {
            if (pfds[idx_c].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                d.drop_client("poll hangup");
            } else {
                if (pfds[idx_c].revents & POLLIN) {
                    std::uint8_t buf[8192];
                    for (unsigned b = 0; b < 8u && d.c_fd >= 0; ++b) {
                        ssize_t n = recv(d.c_fd, buf, sizeof(buf), MSG_DONTWAIT);
                        if (n > 0) {
                            if (!ytm_parser_feed(&d.c_parser, buf, static_cast<std::size_t>(n), on_client_frame, &d)) {
                                if (!d.c_tx.flush(d.c_fd)) { /* best effort */ }
                                d.drop_client(d.shutdown_req ? "shutdown" : "frame close");
                                break;
                            }
                        } else if (n == 0) {
                            d.drop_client("EOF");
                            break;
                        } else if (errno == EINTR) {
                            continue;
                        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
                            break;
                        } else {
                            d.drop_client("recv error");
                            break;
                        }
                    }
                }
                if (d.c_fd >= 0 && !d.c_tx.flush(d.c_fd)) {
                    d.drop_client("tx flush error");
                }
            }
        }

        /* Client handshake / dead-peer timeouts (guard against monotonic wrap when recv sets c_last_rx_ms > tnow). */
        tnow = now_ms();
        if (d.c_fd >= 0) {
            if (!d.c_authed && tnow > d.c_accept_ms && tnow - d.c_accept_ms > 3000ULL) {
                d.drop_client("HELLO timeout");
            } else if (d.c_authed && tnow > d.c_last_rx_ms && tnow - d.c_last_rx_ms > 5000ULL) {
                d.drop_client("keepalive timeout (>5s)");
            }
        }
        /* If no client and jitter buffer is empty, release AudioOut cleanly. */
        if (d.c_fd < 0 && d.w_play_on && d.jb.count == 0u && !d.jb.primed) {
            d.send_worker_play(false);
        }

        /* Feed worker from daemon jitter buffer with optimistic flow control. */
        if (d.w_authed && d.w_play_on && d.w_fd >= 0) {
            for (unsigned burst = 0; burst < 4u && d.w_queued_frames < YTM_WORKER_TARGET_FRAMES; ++burst) {
                std::uint32_t room = YTM_WORKER_TARGET_FRAMES - d.w_queued_frames;
                std::uint32_t want = room < YTM_WORKER_MAX_CHUNK ? room : YTM_WORKER_MAX_CHUNK;
                std::uint32_t got = ytm_jb_pop(&d.jb, pcm_tmp, want);
                if (got == 0u) break;
                if (!d.w_tx.queue(d.w_fd, YTM_WMSG_PCM, 0u, pcm_tmp, got * YTM_BYTES_PER_FRAME)) {
                    d.drop_worker("pcm send error");
                    break;
                }
                d.w_queued_frames += got;
            }
        }

        /* Update proportional clock-drift rate every 200 ms. */
        if (d.w_authed && d.w_fd >= 0 && tnow - d.last_rate_ms >= 200ULL) {
            d.last_rate_ms = tnow;
            std::uint32_t step = ytm_jb_update_rate(&d.jb, d.w_queued_frames);
            std::uint8_t rp[4];
            ytm_put_u32(rp, step);
            (void)d.w_tx.queue(d.w_fd, YTM_WMSG_RATE, 0u, rp, sizeof(rp));
        }

        /* Telemetry every 5 s. */
        if (tnow - d.last_stats_ms >= 5000ULL) {
            d.last_stats_ms = tnow;
            d.send_stats();
        }
    }

    log_msg("SHUTDOWN starting");
    d.drop_client("daemon exit");
    if (d.w_fd >= 0) {
        std::uint8_t hdr[YTM_HEADER_SIZE];
        ytm_put_header(hdr, YTM_WMSG_QUIT, 0u, 0u);
        (void)send_all_blocking(d.w_fd, hdr, sizeof(hdr), 500);
        pollfd pfd{d.w_fd, POLLIN, 0};
        (void)poll(&pfd, 1, 500);
        d.drop_worker("clean shutdown");
    }
    if (d.ext_listen >= 0) close(d.ext_listen);
    if (d.ipc_listen >= 0) close(d.ipc_listen);
    ytm_jb_free(&d.jb);
    notify("ytm-stream stopped cleanly");
    log_msg("SHUTDOWN complete exit=0");
    if (g_log) std::fclose(g_log);
    close(lock_fd);
    return 0;
}
