/* SPDX-License-Identifier: GPL-3.0-or-later */
#pragma once

#include <stdint.h>

#define PROBE_CONFIG_MAGIC 0x59544D50524F4231ULL /* "YTMPROB1" */
#define PROBE_LOG_DIR      "/data/ytm-stream"
#define PROBE_PARENT_LOG   "/data/ytm-stream/probe.log"
#define PROBE_WORKER_LOG   "/data/ytm-stream/probe-worker.log"
#define PROBE_STOP_FILE    "/data/ytm-stream/stop-probe"
#define PROBE_RUNNING_FILE "/data/ytm-stream/probe.running"
#define PROBE_DURATION_SEC 180u

struct ProbeConfig {
    uint64_t magic;
    uint32_t version;
    uint32_t duration_sec;
    uint64_t expected_epoch;

    /* Resolved inside SceShellUI by probe_parent before injection. */
    uint64_t fn_audio_out_init;
    uint64_t fn_audio_out_open;
    uint64_t fn_audio_out_output;
    uint64_t fn_audio_out_close;

    uint64_t fn_open;
    uint64_t fn_write;
    uint64_t fn_close;
    uint64_t fn_access;
    uint64_t fn_unlink;
    uint64_t fn_usleep;

    char log_path[128];
    char stop_path[128];
    char running_path[128];
};
