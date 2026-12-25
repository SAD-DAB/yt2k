/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Phase 3 Minimal PS5 Background-Audio Probe Launcher (ytm-probe.elf).
 *
 * - Locates SceShellUI via sysctl(KERN_PROC_PROC).
 * - Resolves libSceAudioOut.sprx + libkernel* symbols dynamically inside
 *   SceShellUI via kernel_dynlib_handle + dlsym/nid_encode.
 * - Patches those pointers into the embedded pure-C probe_worker.elf image.
 * - Injects the worker via the GPL-3.0-or-later shellui-loader (no Mono,
 *   no UI hooks, zero external sockets, zero hardcoded firmware offsets).
 * - Logs all milestones to /data/ytm-stream/probe.log and checks that
 *   SceShellUI stays alive after injection.
 */

#include "probe_config.h"
#include "../vendor/shellui-loader/stable_shellui_injector.hpp"

#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/user.h>
#include <unistd.h>

extern "C" {
#include <ps5/kernel.h>
#include <ps5/nid.h>
#include "probe_worker_blob.h"

int overlay_abort_requested = 0;
int sceKernelSetProcessName(const char *name);
int sceKernelSendNotificationRequest(int device, void *req, std::size_t size, int blocking);
}

namespace {

struct NotifyRequest {
    char unused[45];
    char message[3075];
};

FILE *g_log = nullptr;

void log_msg(const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    std::fprintf(stderr, "[ytm-probe] %s\n", buf);
    std::fflush(stderr);
    if (g_log) {
        std::fprintf(g_log, "[ytm-probe] %s\n", buf);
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
    if (!data) {
        return false;
    }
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
    if (!handle) {
        return 0;
    }
    std::uint64_t addr = static_cast<std::uint64_t>(kernel_dynlib_dlsym(pid, handle, sym));
    if (valid_addr(addr)) {
        return addr;
    }
    char nid[12]{};
    if (nid_encode(sym, nid)) {
        addr = static_cast<std::uint64_t>(kernel_dynlib_resolve(pid, handle, nid));
        if (valid_addr(addr)) {
            return addr;
        }
    }
    return 0;
}

std::uint64_t resolve_in_handles(pid_t pid, const std::uint32_t *handles, std::size_t n, const char *sym) {
    for (std::size_t i = 0; i < n; ++i) {
        std::uint64_t addr = resolve_in_module(pid, handles[i], sym);
        if (addr != 0) {
            return addr;
        }
    }
    return 0;
}

bool patch_worker_config(std::uint8_t *elf, std::size_t elf_size, const ProbeConfig &cfg) {
    const std::uint64_t magic = PROBE_CONFIG_MAGIC;
    std::size_t hits = 0;
    std::size_t offset = 0;
    if (elf_size < sizeof(cfg)) {
        return false;
    }
    for (std::size_t i = 0; i + sizeof(cfg) <= elf_size; i += 8u) {
        std::uint64_t candidate = 0;
        std::memcpy(&candidate, elf + i, sizeof(candidate));
        if (candidate == magic) {
            std::uint32_t ver = 0;
            std::memcpy(&ver, elf + i + 8u, sizeof(ver));
            if (ver == 1u) {
                ++hits;
                offset = i;
            }
        }
    }
    if (hits != 1u) {
        log_msg("ERROR expected exactly 1 ProbeConfig marker, found %zu", hits);
        return false;
    }
    std::memcpy(elf + offset, &cfg, sizeof(cfg));
    log_msg("Patched ProbeConfig at ELF offset 0x%zx (%zu bytes)", offset, sizeof(cfg));
    return true;
}

bool file_exists(const char *path) {
    return access(path, F_OK) == 0;
}

void write_running_marker(const ProcIdentity &id) {
    int fd = open(PROBE_RUNNING_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0666);
    if (fd >= 0) {
        char buf[64];
        int n = std::snprintf(buf, sizeof(buf), "pid=%d epoch=%llu\n",
                              static_cast<int>(id.pid),
                              static_cast<unsigned long long>(id.epoch));
        if (n > 0) {
            (void)write(fd, buf, static_cast<std::size_t>(n));
        }
        close(fd);
    }
}

bool read_running_epoch(std::uint64_t &epoch_out) {
    epoch_out = 0;
    FILE *f = std::fopen(PROBE_RUNNING_FILE, "r");
    if (!f) {
        return false;
    }
    char buf[64]{};
    bool ok = false;
    if (std::fgets(buf, sizeof(buf), f)) {
        const char *p = std::strstr(buf, "epoch=");
        if (p) {
            epoch_out = std::strtoull(p + 6, nullptr, 10);
            ok = epoch_out != 0;
        }
    }
    std::fclose(f);
    return ok;
}

} // namespace

int main() {
    (void)sceKernelSetProcessName("ytm-probe.elf");

    if (mkdir(PROBE_LOG_DIR, 0777) != 0 && errno != EEXIST) {
        notify("ytm-probe: mkdir failed errno=%d", errno);
        return 1;
    }
    (void)chmod(PROBE_LOG_DIR, 0777);

    g_log = std::fopen(PROBE_PARENT_LOG, "a");
    log_msg("================ START ytm-probe ================");

    const std::uint32_t fw = kernel_get_fw_version();
    std::uint32_t sdk_ver = 0;
    std::size_t sdk_len = sizeof(sdk_ver);
    const bool have_sdk = sysctlbyname("kern.sdk_version", &sdk_ver, &sdk_len, nullptr, 0) == 0;
    log_msg("fw=0x%08x sdk=%s0x%08x", fw, have_sdk ? "" : "unknown/", sdk_ver);

    ProcIdentity shellui{};
    if (!find_shellui(shellui)) {
        log_msg("REFUSED: unique SceShellUI not found");
        notify("ytm-probe: SceShellUI not found");
        if (g_log) std::fclose(g_log);
        return 1;
    }
    log_msg("SceShellUI pid=%d epoch=%llu",
            static_cast<int>(shellui.pid),
            static_cast<unsigned long long>(shellui.epoch));

    if (file_exists(PROBE_RUNNING_FILE)) {
        std::uint64_t prev_epoch = 0;
        if (read_running_epoch(prev_epoch) && prev_epoch == shellui.epoch) {
            log_msg("REFUSED: probe already running for this SceShellUI epoch");
            notify("ytm-probe: already running (create stop-probe first)");
            if (g_log) std::fclose(g_log);
            return 1;
        }
        log_msg("Clearing stale running marker (prev_epoch=%llu)",
                static_cast<unsigned long long>(prev_epoch));
        (void)unlink(PROBE_RUNNING_FILE);
    }

    /* Pre-remove stale stop marker before starting a fresh run. */
    (void)unlink(PROBE_STOP_FILE);

    std::uint32_t audioout = 0;
    std::uint32_t ksys = 0;
    std::uint32_t kbase = 0;
    std::uint32_t libc_int = 0;
    (void)kernel_dynlib_handle(shellui.pid, "libSceAudioOut.sprx", &audioout);
    (void)kernel_dynlib_handle(shellui.pid, "libkernel_sys.sprx", &ksys);
    (void)kernel_dynlib_handle(shellui.pid, "libkernel.sprx", &kbase);
    (void)kernel_dynlib_handle(shellui.pid, "libSceLibcInternal.sprx", &libc_int);
    log_msg("handles audioout=%u ksys=%u kbase=%u libc=%u", audioout, ksys, kbase, libc_int);

    const std::uint32_t k_handles[] = {ksys, kbase, 0x1u, 0x2001u, libc_int};
    const std::size_t k_count = sizeof(k_handles) / sizeof(k_handles[0]);

    ProbeConfig cfg{};
    cfg.magic = PROBE_CONFIG_MAGIC;
    cfg.version = 1u;
    cfg.duration_sec = PROBE_DURATION_SEC;
    cfg.expected_epoch = shellui.epoch;
    std::snprintf(cfg.log_path, sizeof(cfg.log_path), "%s", PROBE_WORKER_LOG);
    std::snprintf(cfg.stop_path, sizeof(cfg.stop_path), "%s", PROBE_STOP_FILE);
    std::snprintf(cfg.running_path, sizeof(cfg.running_path), "%s", PROBE_RUNNING_FILE);

    cfg.fn_audio_out_init   = resolve_in_module(shellui.pid, audioout, "sceAudioOutInit");
    cfg.fn_audio_out_open   = resolve_in_module(shellui.pid, audioout, "sceAudioOutOpen");
    cfg.fn_audio_out_output = resolve_in_module(shellui.pid, audioout, "sceAudioOutOutput");
    cfg.fn_audio_out_close  = resolve_in_module(shellui.pid, audioout, "sceAudioOutClose");

    cfg.fn_open   = resolve_in_handles(shellui.pid, k_handles, k_count, "open");
    cfg.fn_write  = resolve_in_handles(shellui.pid, k_handles, k_count, "write");
    cfg.fn_close  = resolve_in_handles(shellui.pid, k_handles, k_count, "close");
    cfg.fn_access = resolve_in_handles(shellui.pid, k_handles, k_count, "access");
    cfg.fn_unlink = resolve_in_handles(shellui.pid, k_handles, k_count, "unlink");
    cfg.fn_usleep = resolve_in_handles(shellui.pid, k_handles, k_count, "sceKernelUsleep");

    log_msg("AudioOut init=0x%llx open=0x%llx output=0x%llx close=0x%llx",
            static_cast<unsigned long long>(cfg.fn_audio_out_init),
            static_cast<unsigned long long>(cfg.fn_audio_out_open),
            static_cast<unsigned long long>(cfg.fn_audio_out_output),
            static_cast<unsigned long long>(cfg.fn_audio_out_close));
    log_msg("Kernel open=0x%llx write=0x%llx close=0x%llx access=0x%llx unlink=0x%llx usleep=0x%llx",
            static_cast<unsigned long long>(cfg.fn_open),
            static_cast<unsigned long long>(cfg.fn_write),
            static_cast<unsigned long long>(cfg.fn_close),
            static_cast<unsigned long long>(cfg.fn_access),
            static_cast<unsigned long long>(cfg.fn_unlink),
            static_cast<unsigned long long>(cfg.fn_usleep));

    if (!cfg.fn_audio_out_init || !cfg.fn_audio_out_open ||
        !cfg.fn_audio_out_output || !cfg.fn_audio_out_close) {
        log_msg("REFUSED: missing required libSceAudioOut.sprx symbol(s)");
        notify("ytm-probe: missing AudioOut symbols");
        if (g_log) std::fclose(g_log);
        return 1;
    }

    /* Pre-create worker log with permissive mode so SceShellUI can append. */
    {
        int wfd = open(PROBE_WORKER_LOG, O_WRONLY | O_CREAT | O_APPEND, 0666);
        if (wfd >= 0) {
            close(wfd);
            (void)chmod(PROBE_WORKER_LOG, 0666);
        }
    }

    auto *worker_elf = static_cast<std::uint8_t *>(std::malloc(probe_worker_elf_size));
    if (!worker_elf) {
        notify("ytm-probe: out of memory");
        if (g_log) std::fclose(g_log);
        return 1;
    }
    std::memcpy(worker_elf, probe_worker_elf, probe_worker_elf_size);
    if (!patch_worker_config(worker_elf, probe_worker_elf_size, cfg)) {
        std::free(worker_elf);
        notify("ytm-probe: failed to patch worker config");
        if (g_log) std::fclose(g_log);
        return 1;
    }

    write_running_marker(shellui);

    const auto res = common_fps::ps5::inject_shellui_stable(
        shellui.pid,
        worker_elf,
        probe_worker_elf_size,
        common_fps::ps5::StableInjectionMode::StartRendererThread,
        shellui.epoch);
    std::free(worker_elf);

    log_msg("INJECT stage=%s auth_changed=%d auth_restored=%d attached=%d elf_loaded=%d "
            "payload_args=%d stager=%d funcs=%d stack_ok=%d bootstrap=%d pthread_ok=%d "
            "pthread_rc=%d regs_ok=%d left_stopped=%d detached=%d resolved=%u unresolved=%u first_unres=%s",
            common_fps::ps5::stable_injection_stage_name(res.stage),
            int(res.auth_changed), int(res.auth_restored), int(res.attached),
            int(res.elf_loaded), int(res.payload_args_ready), int(res.remote_stager_ready),
            int(res.remote_functions_ready), int(res.target_stack_preserved),
            int(res.bootstrap_started), int(res.pthread_create_ok), res.pthread_create_rc,
            int(res.registers_restored), int(res.target_left_stopped), int(res.detached),
            res.imports_resolved, res.imports_unresolved,
            res.first_unresolved ? res.first_unresolved : "(none)");

    if (!res.pthread_create_ok) {
        (void)unlink(PROBE_RUNNING_FILE);
        notify("ytm-probe FAILED at stage=%s (rc=%d)",
               common_fps::ps5::stable_injection_stage_name(res.stage),
               res.pthread_create_rc);
        if (g_log) std::fclose(g_log);
        return 1;
    }

    notify("ytm-probe: 440Hz tone started (%us). Launch a game now!", cfg.duration_sec);

    /* Confirm SceShellUI stayed alive for 5 s with identical PID/epoch. */
    sleep(5);
    ProcIdentity after{};
    if (!find_shellui(after) || after.pid != shellui.pid || after.epoch != shellui.epoch) {
        log_msg("WARNING: SceShellUI identity changed after 5s (pid=%d epoch=%llu)",
                static_cast<int>(after.pid),
                static_cast<unsigned long long>(after.epoch));
        notify("ytm-probe WARNING: SceShellUI restarted");
    } else {
        log_msg("ALIVE check OK after 5s (same SceShellUI pid=%d)", static_cast<int>(after.pid));
    }

    log_msg("DONE parent exit=0");
    if (g_log) std::fclose(g_log);
    return 0;
}
