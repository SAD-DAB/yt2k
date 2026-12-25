/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Daemon-side stereo S16LE jitter buffer and proportional clock-drift controller.
 *
 * - Capacity: 4000 ms (192,000 stereo frames = 768 KB, allocated on heap).
 * - Target: configurable (default 1500 ms), prime threshold (default 1000 ms).
 * - Drift controller: deadband +/-50 ms; gentle +/-1000 ppm (+/-0.1%) trim
 *   inside +/-500 ms error, ramping up to +/-8000 ppm (+/-0.8%) only on large
 *   burst/skew excursions.
 * - High watermark (target + 1000 ms): drops oldest excess (preferring silent
 *   frames first) back to target and increments overflows + slipped_frames.
 * - Underrun: emits zeros with a 2 ms fade-out/fade-in envelope to avoid clicks.
 */
#pragma once

#include "ytm_proto.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define YTM_JB_CAP_FRAMES ((uint32_t)((YTM_JITTER_CAP_MS * YTM_SAMPLE_RATE) / 1000u))

struct ytm_jitter_buf {
    int16_t *pcm; /* capacity * 2 samples */
    uint32_t capacity;
    uint32_t target_frames;
    uint32_t prime_frames;
    uint32_t high_frames;

    uint32_t head;
    uint32_t count;
    int      primed;

    /* 2 ms click-free fade state (96 frames @ 48 kHz). */
    int16_t  last_l;
    int16_t  last_r;
    uint32_t fade_in_rem;
    int      need_fade_out;

    /* Proportional drift state (Q16 step, 65536 = 1.0x exact). */
    uint32_t step_q16;

    /* Telemetry counters */
    uint32_t underruns;
    uint32_t overflows;
    uint32_t slipped_frames;
};

static inline void ytm_jb_shed_excess(struct ytm_jitter_buf *jb);

static inline void ytm_jb_set_latency(struct ytm_jitter_buf *jb,
                                      uint32_t target_ms, uint32_t prime_ms) {
    if (target_ms < 400u) target_ms = 400u;
    if (target_ms > 3000u) target_ms = 3000u;
    if (prime_ms < 200u) prime_ms = 200u;
    if (prime_ms > target_ms) prime_ms = target_ms;

    jb->target_frames = (target_ms * YTM_SAMPLE_RATE) / 1000u;
    jb->prime_frames = (prime_ms * YTM_SAMPLE_RATE) / 1000u;
    jb->high_frames = jb->target_frames + YTM_SAMPLE_RATE; /* target + 1000 ms */
    if (jb->high_frames > jb->capacity - 1024u) {
        jb->high_frames = jb->capacity - 1024u;
    }
    if (!jb->primed && jb->count >= jb->prime_frames) {
        jb->primed = 1;
        jb->fade_in_rem = 96u;
    }
    if (jb->count > jb->high_frames) {
        ytm_jb_shed_excess(jb);
    }
}

static inline int ytm_jb_init(struct ytm_jitter_buf *jb,
                              uint32_t target_ms, uint32_t prime_ms) {
    memset(jb, 0, sizeof(*jb));
    jb->capacity = YTM_JB_CAP_FRAMES;
    jb->pcm = (int16_t *)calloc((size_t)jb->capacity * 2u, sizeof(int16_t));
    if (!jb->pcm) {
        return 0;
    }
    ytm_jb_set_latency(jb, target_ms, prime_ms);
    jb->step_q16 = 65536u;
    return 1;
}

static inline void ytm_jb_free(struct ytm_jitter_buf *jb) {
    free(jb->pcm);
    jb->pcm = NULL;
    jb->capacity = 0;
    jb->count = 0;
    jb->head = 0;
}

static inline void ytm_jb_reset(struct ytm_jitter_buf *jb) {
    jb->head = 0;
    jb->count = 0;
    jb->primed = 0;
    jb->last_l = 0;
    jb->last_r = 0;
    jb->fade_in_rem = 96u;
    jb->need_fade_out = 0;
    jb->step_q16 = 65536u;
}

static inline int ytm_jb_frame_is_silent(const struct ytm_jitter_buf *jb, uint32_t idx) {
    int16_t l = jb->pcm[idx * 2u];
    int16_t r = jb->pcm[idx * 2u + 1u];
    return (l >= -8 && l <= 8 && r >= -8 && r <= 8);
}

/* Drop oldest frames (preferring silent run near head) down to target_frames. */
static inline void ytm_jb_shed_excess(struct ytm_jitter_buf *jb) {
    if (jb->count <= jb->target_frames) {
        return;
    }
    uint32_t drop = jb->count - jb->target_frames;
    /* Try compacting contiguous silent frames from anywhere in the oldest half. */
    uint32_t max_scan = jb->count / 2u;
    if (drop > 0u && max_scan > 0u) {
        uint32_t removed = 0u;
        uint32_t write_rel = 0u;
        for (uint32_t i = 0u; i < jb->count; ++i) {
            uint32_t src = (jb->head + i) % jb->capacity;
            if (i < max_scan && removed < drop && ytm_jb_frame_is_silent(jb, src)) {
                ++removed;
                continue;
            }
            if (removed > 0u) {
                uint32_t dst = (jb->head + write_rel) % jb->capacity;
                jb->pcm[dst * 2u] = jb->pcm[src * 2u];
                jb->pcm[dst * 2u + 1u] = jb->pcm[src * 2u + 1u];
            }
            ++write_rel;
        }
        jb->count -= removed;
        jb->slipped_frames += removed;
        drop -= removed;
    }
    if (drop > 0u && drop <= jb->count) {
        jb->head = (jb->head + drop) % jb->capacity;
        jb->count -= drop;
        jb->slipped_frames += drop;
        jb->fade_in_rem = 96u;
    }
    ++jb->overflows;
}

static inline void ytm_jb_push(struct ytm_jitter_buf *jb, const uint8_t *bytes, uint32_t len) {
    uint32_t frames = len / 4u;
    for (uint32_t i = 0u; i < frames; ++i) {
        if (jb->count >= jb->capacity) {
            jb->head = (jb->head + 1u) % jb->capacity;
            --jb->count;
            ++jb->slipped_frames;
        }
        uint32_t at = (jb->head + jb->count) % jb->capacity;
        int16_t l = (int16_t)((uint16_t)bytes[i * 4u] | ((uint16_t)bytes[i * 4u + 1u] << 8));
        int16_t r = (int16_t)((uint16_t)bytes[i * 4u + 2u] | ((uint16_t)bytes[i * 4u + 3u] << 8));
        jb->pcm[at * 2u] = l;
        jb->pcm[at * 2u + 1u] = r;
        ++jb->count;
    }
    if (!jb->primed && jb->count >= jb->prime_frames) {
        jb->primed = 1;
        jb->fade_in_rem = 96u;
    }
    if (jb->count > jb->high_frames) {
        ytm_jb_shed_excess(jb);
    }
}

/* Pop up to max_frames into out_pcm (little-endian S16 bytes). Returns frame count written. */
static inline uint32_t ytm_jb_pop(struct ytm_jitter_buf *jb, uint8_t *out_bytes, uint32_t max_frames) {
    if (!jb->primed) {
        if (jb->need_fade_out) {
            /* Emit 96-frame (2 ms) ramp-down from last sample to zero. */
            uint32_t n = max_frames < 96u ? max_frames : 96u;
            for (uint32_t i = 0u; i < n; ++i) {
                int32_t scale = (int32_t)(n - 1u - i);
                int16_t l = (int16_t)(((int32_t)jb->last_l * scale) / (int32_t)n);
                int16_t r = (int16_t)(((int32_t)jb->last_r * scale) / (int32_t)n);
                ytm_put_u16(out_bytes + i * 4u, (uint16_t)l);
                ytm_put_u16(out_bytes + i * 4u + 2u, (uint16_t)r);
            }
            jb->last_l = 0;
            jb->last_r = 0;
            jb->need_fade_out = 0;
            return n;
        }
        return 0u;
    }

    if (jb->count == 0u) {
        jb->primed = 0;
        jb->need_fade_out = (jb->last_l != 0 || jb->last_r != 0);
        ++jb->underruns;
        return 0u;
    }

    uint32_t take = jb->count < max_frames ? jb->count : max_frames;
    for (uint32_t i = 0u; i < take; ++i) {
        int16_t l = jb->pcm[jb->head * 2u];
        int16_t r = jb->pcm[jb->head * 2u + 1u];
        if (jb->fade_in_rem > 0u) {
            int32_t gain = (int32_t)(96u - jb->fade_in_rem + 1u);
            l = (int16_t)(((int32_t)l * gain) / 96);
            r = (int16_t)(((int32_t)r * gain) / 96);
            --jb->fade_in_rem;
        }
        ytm_put_u16(out_bytes + i * 4u, (uint16_t)l);
        ytm_put_u16(out_bytes + i * 4u + 2u, (uint16_t)r);
        jb->last_l = l;
        jb->last_r = r;
        jb->head = (jb->head + 1u) % jb->capacity;
        --jb->count;
    }
    if (jb->count == 0u) {
        jb->primed = 0;
        jb->need_fade_out = (jb->last_l != 0 || jb->last_r != 0);
        ++jb->underruns;
    }
    return take;
}

/*
 * Recompute Q16 resampling step from current fill error relative to target.
 * Deadband: +/-50 ms (2400 frames).
 * Normal drift range (+/-50..+/-500 ms): linearly scales up to +/-1000 ppm (+/-66 Q16).
 * Clamp: +/-1200 ppm (+/-79 Q16 = +/-0.12%) — >5x observed hardware skew while
 * eliminating audible pitch/speed warping during transient sender stalls.
 */
static inline uint32_t ytm_jb_update_rate(struct ytm_jitter_buf *jb, uint32_t worker_queued) {
    if (!jb->primed) {
        jb->step_q16 = 65536u;
        return jb->step_q16;
    }
    int64_t total = (int64_t)jb->count + (int64_t)worker_queued;
    int64_t target = (int64_t)jb->target_frames + (int64_t)YTM_WORKER_TARGET_FRAMES;
    int64_t err = total - target;

    const int64_t deadband = 2400;   /* 50 ms */
    const int64_t normal_hi = 24000; /* 500 ms */
    int64_t wanted = 65536;

    if (err > deadband) {
        int64_t mag = err - deadband;
        if (mag <= normal_hi - deadband) {
            wanted = 65536 + (mag * 66) / (normal_hi - deadband);
        } else {
            int64_t extra = mag - (normal_hi - deadband);
            if (extra > 24000) extra = 24000;
            wanted = 65536 + 66 + (extra * (79 - 66)) / 24000;
        }
    } else if (err < -deadband) {
        int64_t mag = (-err) - deadband;
        if (mag <= normal_hi - deadband) {
            wanted = 65536 - (mag * 66) / (normal_hi - deadband);
        } else {
            int64_t extra = mag - (normal_hi - deadband);
            if (extra > 24000) extra = 24000;
            wanted = 65536 - 66 - (extra * (79 - 66)) / 24000;
        }
    }

    /* Smooth transition that always converges exactly to wanted (no /4 truncation stall). */
    int64_t cur = (int64_t)jb->step_q16;
    int64_t diff = wanted - cur;
    if (diff > 0) cur += (diff + 3) / 4;
    else if (diff < 0) cur -= ((-diff) + 3) / 4;
    if (cur < 65457) cur = 65457; /* -0.12% clamp */
    if (cur > 65615) cur = 65615; /* +0.12% clamp */
    jb->step_q16 = (uint32_t)cur;
    return jb->step_q16;
}
