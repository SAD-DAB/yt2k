/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Daemon-side float32 DSP chain for yt2k v2 (runs outside SceShellUI):
 *   1. 3-band Biquad EQ (RBJ Cookbook, 48 kHz stereo):
 *      - Bass:   low-shelf  @ 100 Hz,  Q=0.70710678, -12..+12 dB
 *      - Mid:    peaking    @ 1000 Hz, Q=0.9,        -12..+12 dB
 *      - Treble: high-shelf @ 8000 Hz, Q=0.70710678, -12..+12 dB
 *   2. Volume (0..150%) + Mute with ~10 ms (480-frame) linear gain ramp.
 *   3. Soft limiter above +/-0.92 full scale before int16 clamp (anti-wrap).
 *   4. Per-chunk L/R Peak & RMS level meters.
 */
#pragma once

#include <math.h>
#include <stdint.h>
#include <string.h>

#define YTM_DSP_PI 3.14159265358979323846
#define YTM_DSP_RAMP_FRAMES 480.0f /* 10 ms @ 48 kHz */

struct ytm_biquad {
    float b0, b1, b2, a1, a2;
    float z1[2], z2[2]; /* L/R transposed direct form II state */
};

struct ytm_dsp_settings {
    int   volume_pct;   /* 0..150 */
    int   muted;        /* 0 or 1 */
    float bass_db;      /* -12..+12 */
    float mid_db;       /* -12..+12 */
    float treble_db;    /* -12..+12 */
};

struct ytm_dsp_meter {
    float peak_l;
    float peak_r;
    float rms_l;
    float rms_r;
};

struct ytm_dsp {
    struct ytm_dsp_settings cfg;
    float sample_rate;

    struct ytm_biquad bass;
    struct ytm_biquad mid;
    struct ytm_biquad treble;
    int eq_active;

    float cur_gain;
    float target_gain;

    /* Rolling meter window */
    float peak_l;
    float peak_r;
    double sum_sq_l;
    double sum_sq_r;
    uint32_t meter_frames;
};

static inline float ytm_dsp_clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline void ytm_biquad_reset(struct ytm_biquad *q) {
    q->z1[0] = q->z1[1] = 0.0f;
    q->z2[0] = q->z2[1] = 0.0f;
}

static inline void ytm_biquad_identity(struct ytm_biquad *q) {
    q->b0 = 1.0f; q->b1 = 0.0f; q->b2 = 0.0f;
    q->a1 = 0.0f; q->a2 = 0.0f;
}

static inline void ytm_biquad_lowshelf(struct ytm_biquad *q, float fs, float fc, float Q, float gain_db) {
    if (fabsf(gain_db) < 0.05f) { ytm_biquad_identity(q); return; }
    double A = pow(10.0, (double)gain_db / 40.0);
    double w0 = 2.0 * YTM_DSP_PI * (double)fc / (double)fs;
    double cosw = cos(w0);
    double sinw = sin(w0);
    double alpha = sinw / (2.0 * (double)Q);
    double sqA = 2.0 * sqrt(A) * alpha;
    double a0 = (A + 1.0) + (A - 1.0) * cosw + sqA;
    q->b0 = (float)((A * ((A + 1.0) - (A - 1.0) * cosw + sqA)) / a0);
    q->b1 = (float)((2.0 * A * ((A - 1.0) - (A + 1.0) * cosw)) / a0);
    q->b2 = (float)((A * ((A + 1.0) - (A - 1.0) * cosw - sqA)) / a0);
    q->a1 = (float)((-2.0 * ((A - 1.0) + (A + 1.0) * cosw)) / a0);
    q->a2 = (float)(((A + 1.0) + (A - 1.0) * cosw - sqA) / a0);
}

static inline void ytm_biquad_highshelf(struct ytm_biquad *q, float fs, float fc, float Q, float gain_db) {
    if (fabsf(gain_db) < 0.05f) { ytm_biquad_identity(q); return; }
    double A = pow(10.0, (double)gain_db / 40.0);
    double w0 = 2.0 * YTM_DSP_PI * (double)fc / (double)fs;
    double cosw = cos(w0);
    double sinw = sin(w0);
    double alpha = sinw / (2.0 * (double)Q);
    double sqA = 2.0 * sqrt(A) * alpha;
    double a0 = (A + 1.0) - (A - 1.0) * cosw + sqA;
    q->b0 = (float)((A * ((A + 1.0) + (A - 1.0) * cosw + sqA)) / a0);
    q->b1 = (float)((-2.0 * A * ((A - 1.0) + (A + 1.0) * cosw)) / a0);
    q->b2 = (float)((A * ((A + 1.0) + (A - 1.0) * cosw - sqA)) / a0);
    q->a1 = (float)((2.0 * ((A - 1.0) - (A + 1.0) * cosw)) / a0);
    q->a2 = (float)(((A + 1.0) - (A - 1.0) * cosw - sqA) / a0);
}

static inline void ytm_biquad_peaking(struct ytm_biquad *q, float fs, float fc, float Q, float gain_db) {
    if (fabsf(gain_db) < 0.05f) { ytm_biquad_identity(q); return; }
    double A = pow(10.0, (double)gain_db / 40.0);
    double w0 = 2.0 * YTM_DSP_PI * (double)fc / (double)fs;
    double cosw = cos(w0);
    double sinw = sin(w0);
    double alpha = sinw / (2.0 * (double)Q);
    double a0 = 1.0 + alpha / A;
    q->b0 = (float)((1.0 + alpha * A) / a0);
    q->b1 = (float)((-2.0 * cosw) / a0);
    q->b2 = (float)((1.0 - alpha * A) / a0);
    q->a1 = (float)((-2.0 * cosw) / a0);
    q->a2 = (float)((1.0 - alpha / A) / a0);
}

static inline float ytm_biquad_step(struct ytm_biquad *q, int ch, float x) {
    float y = q->b0 * x + q->z1[ch];
    q->z1[ch] = q->b1 * x - q->a1 * y + q->z2[ch];
    q->z2[ch] = q->b2 * x - q->a2 * y;
    return y;
}

static inline float ytm_soft_limit(float x) {
    const float knee = 0.92f;
    const float headroom = 0.08f;
    if (x > knee) {
        return knee + headroom * tanhf((x - knee) / headroom);
    }
    if (x < -knee) {
        return -knee - headroom * tanhf((-x - knee) / headroom);
    }
    return x;
}

static inline void ytm_dsp_apply_settings(struct ytm_dsp *d, const struct ytm_dsp_settings *s) {
    int vol = s->volume_pct;
    if (vol < 0) vol = 0;
    if (vol > 150) vol = 150;
    d->cfg.volume_pct = vol;
    d->cfg.muted = s->muted ? 1 : 0;
    d->cfg.bass_db = ytm_dsp_clampf(s->bass_db, -12.0f, 12.0f);
    d->cfg.mid_db = ytm_dsp_clampf(s->mid_db, -12.0f, 12.0f);
    d->cfg.treble_db = ytm_dsp_clampf(s->treble_db, -12.0f, 12.0f);

    d->target_gain = d->cfg.muted ? 0.0f : ((float)d->cfg.volume_pct / 100.0f);
    d->eq_active = (fabsf(d->cfg.bass_db) >= 0.05f ||
                    fabsf(d->cfg.mid_db) >= 0.05f ||
                    fabsf(d->cfg.treble_db) >= 0.05f);

    ytm_biquad_lowshelf(&d->bass, d->sample_rate, 100.0f, 0.70710678f, d->cfg.bass_db);
    ytm_biquad_peaking(&d->mid, d->sample_rate, 1000.0f, 0.9f, d->cfg.mid_db);
    ytm_biquad_highshelf(&d->treble, d->sample_rate, 8000.0f, 0.70710678f, d->cfg.treble_db);
}

static inline void ytm_dsp_init(struct ytm_dsp *d, float sample_rate) {
    memset(d, 0, sizeof(*d));
    d->sample_rate = (sample_rate > 0.0f) ? sample_rate : 48000.0f;
    struct ytm_dsp_settings def = {100, 0, 0.0f, 0.0f, 0.0f};
    ytm_dsp_apply_settings(d, &def);
    d->cur_gain = 1.0f;
}

static inline void ytm_dsp_reset_state(struct ytm_dsp *d) {
    ytm_biquad_reset(&d->bass);
    ytm_biquad_reset(&d->mid);
    ytm_biquad_reset(&d->treble);
}

static inline void ytm_dsp_process_s16le(struct ytm_dsp *d, uint8_t *bytes, uint32_t frames) {
    const int unity_gain = (fabsf(d->cur_gain - 1.0f) < 1e-4f &&
                            fabsf(d->target_gain - 1.0f) < 1e-4f);
    const int bypass = (!d->eq_active && unity_gain);
    const float max_step = 1.5f / YTM_DSP_RAMP_FRAMES; /* smooth ~10 ms ramp */

    for (uint32_t i = 0; i < frames; ++i) {
        int16_t raw_l = (int16_t)((uint16_t)bytes[i * 4u] | ((uint16_t)bytes[i * 4u + 1u] << 8));
        int16_t raw_r = (int16_t)((uint16_t)bytes[i * 4u + 2u] | ((uint16_t)bytes[i * 4u + 3u] << 8));
        float l = (float)raw_l / 32768.0f;
        float r = (float)raw_r / 32768.0f;

        if (!bypass) {
            if (d->eq_active) {
                l = ytm_biquad_step(&d->bass, 0, l);
                l = ytm_biquad_step(&d->mid, 0, l);
                l = ytm_biquad_step(&d->treble, 0, l);
                r = ytm_biquad_step(&d->bass, 1, r);
                r = ytm_biquad_step(&d->mid, 1, r);
                r = ytm_biquad_step(&d->treble, 1, r);
            }

            float diff = d->target_gain - d->cur_gain;
            if (fabsf(diff) <= max_step) d->cur_gain = d->target_gain;
            else d->cur_gain += (diff > 0.0f) ? max_step : -max_step;

            l = ytm_soft_limit(l * d->cur_gain);
            r = ytm_soft_limit(r * d->cur_gain);

            int32_t il = (int32_t)lrintf(l * 32767.0f);
            int32_t ir = (int32_t)lrintf(r * 32767.0f);
            if (il < -32768) il = -32768;
            if (il > 32767) il = 32767;
            if (ir < -32768) ir = -32768;
            if (ir > 32767) ir = 32767;
            bytes[i * 4u + 0u] = (uint8_t)((uint16_t)il & 0xffu);
            bytes[i * 4u + 1u] = (uint8_t)(((uint16_t)il >> 8) & 0xffu);
            bytes[i * 4u + 2u] = (uint8_t)((uint16_t)ir & 0xffu);
            bytes[i * 4u + 3u] = (uint8_t)(((uint16_t)ir >> 8) & 0xffu);
        }

        float al = fabsf(l);
        float ar = fabsf(r);
        if (al > d->peak_l) d->peak_l = al;
        if (ar > d->peak_r) d->peak_r = ar;
        d->sum_sq_l += (double)l * (double)l;
        d->sum_sq_r += (double)r * (double)r;
        ++d->meter_frames;
    }
}

static inline struct ytm_dsp_meter ytm_dsp_take_meter(struct ytm_dsp *d) {
    struct ytm_dsp_meter m;
    m.peak_l = d->peak_l;
    m.peak_r = d->peak_r;
    if (d->meter_frames > 0u) {
        m.rms_l = (float)sqrt(d->sum_sq_l / (double)d->meter_frames);
        m.rms_r = (float)sqrt(d->sum_sq_r / (double)d->meter_frames);
    } else {
        m.rms_l = 0.0f;
        m.rms_r = 0.0f;
    }
    d->peak_l = 0.0f;
    d->peak_r = 0.0f;
    d->sum_sq_l = 0.0;
    d->sum_sq_r = 0.0;
    d->meter_frames = 0u;
    return m;
}
