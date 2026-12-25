/*
 * Common FPS for PS5
 * Copyright (C) 2026 porhe911
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/types.h>

namespace common_fps::ps5 {

enum class StableInjectionMode : std::uint8_t {
    StartRendererThread,
    ExerciseStagerWithoutThread,
};

// Last injector milestone reached. Kept in the result so a bounded diagnostic
// run can distinguish target attach, symbol lookup, mapping, and bootstrap.
enum class StableInjectionStage : std::uint8_t {
    Start, AuthRead, AuthSet, PtraceAttach, ResolvePthread, MapElf,
    PayloadArgs, CopyEpoch, MapStager, ProtectStager, CopyStager,
    ResolveAttributes, MapFunctions, CopyFunctions, ValidateTrap,
    RunBootstrap, ReadBootstrap, Detach, RestoreAuth, Complete
};

inline constexpr const char* stable_injection_stage_name(StableInjectionStage stage) noexcept {
    switch (stage) {
        case StableInjectionStage::Start: return "start";
        case StableInjectionStage::AuthRead: return "auth-read";
        case StableInjectionStage::AuthSet: return "auth-set";
        case StableInjectionStage::PtraceAttach: return "ptrace-attach";
        case StableInjectionStage::ResolvePthread: return "resolve-pthread";
        case StableInjectionStage::MapElf: return "map-elf";
        case StableInjectionStage::PayloadArgs: return "payload-args";
        case StableInjectionStage::CopyEpoch: return "copy-epoch";
        case StableInjectionStage::MapStager: return "map-stager";
        case StableInjectionStage::ProtectStager: return "protect-stager";
        case StableInjectionStage::CopyStager: return "copy-stager";
        case StableInjectionStage::ResolveAttributes: return "resolve-attributes";
        case StableInjectionStage::MapFunctions: return "map-functions";
        case StableInjectionStage::CopyFunctions: return "copy-functions";
        case StableInjectionStage::ValidateTrap: return "validate-trap";
        case StableInjectionStage::RunBootstrap: return "run-bootstrap";
        case StableInjectionStage::ReadBootstrap: return "read-bootstrap";
        case StableInjectionStage::Detach: return "detach";
        case StableInjectionStage::RestoreAuth: return "restore-auth";
        case StableInjectionStage::Complete: return "complete";
    }
    return "unknown";
}

// The first six words retain the elfldr payload ABI; the overlay identity follows.
struct PayloadStartupContext {
    std::uint64_t payload_args[6];
    std::uint64_t expected_epoch;
};
static_assert(offsetof(PayloadStartupContext, expected_epoch) == 0x30);

inline constexpr int kPthreadCreateSkippedRc = -778;

struct StableInjectionResult {
    StableInjectionStage stage = StableInjectionStage::Start;
    bool auth_changed = false;
    bool auth_restored = false;
    bool attached = false;
    bool elf_loaded = false;
    bool payload_args_ready = false;
    bool remote_stager_ready = false;
    bool remote_functions_ready = false;
    bool target_stack_preserved = false;
    bool bootstrap_started = false;
    bool thread_start_requested = false;
    bool pthread_create_ok = false;
    bool registers_restored = true;
    bool target_left_stopped = false;
    bool detached = false;
    bool trace_continue_seen = false;
    bool trace_stop_seen = false;
    int pthread_create_rc = -1;
    unsigned imports_resolved = 0;
    unsigned imports_unresolved = 0;
    const char* first_unresolved = nullptr;
};

/*
 * Reconstruct the hardware-proven v0.28b loader contract:
 *
 *   debugger auth -> one PT_ATTACH -> ELF map -> full payload args
 *   -> remote pthread_create -> PT_DETACH(0) -> restore original auth
 *
 * The controller never replaces a live ShellUI thread with the payload entry.
 */
[[nodiscard]] StableInjectionResult inject_shellui_stable(
    pid_t shellui_pid,
    const std::uint8_t* renderer_elf,
    std::size_t renderer_size,
    StableInjectionMode mode =
        StableInjectionMode::StartRendererThread,
    std::uint64_t expected_epoch = 0) noexcept;

} // namespace common_fps::ps5
