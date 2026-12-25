/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * Daemon-side float32 DSP chain for yt2k v2.3 (runs outside SceShellUI):
 *   1. 10-band ISO graphic Biquad EQ (RBJ Cookbook, 48 kHz stereo, +/-12 dB):
 *      - Band 0:    low-shelf  @    31.25 Hz, Q=0.70710678
 *      - Bands 1-8: peaking    @ 62.5, 125, 250, 500, 1000, 2000, 4000, 8000 Hz, Q=1.414
 *      - Band 9:    high-shelf @ 16000 Hz,    Q=0.70710678
 *      (Identity bands skipped; exact bit-transparent bypass when flat & unity gain.)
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
#define YTM_EQ_BANDS 10

static const float YTM_EQ_FREQS[YTM_EQ_BANDS] = {
    31.25f, 62.5f, 125.0f, 250.0f, 500.0f, 1000.0f, 2000.0f, 4000.0f, 8000.0f, 16000.0f
};

struct ytm_biquad {
    float b0, b1, b2, a1, a2;
    float z1[2], z2[2]; /* L/R transposed direct form II state */
    int active;
};

struct ytm_dsp_settings {
    int   volume_pct;              /* 0..150 */
    int   muted;                   /* 0 or 1 */
    float eq_db[YTM_EQ_BANDS];     /* -12..+12 per band */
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

    struct ytm_biquad bands[YTM_EQ_BANDS];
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
    q->active = 0;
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
    q->active = 1;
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
    q->active = 1;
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
    q->active = 1;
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

    int any_active = 0;
    for (int b = 0; b < YTM_EQ_BANDS; ++b) {
        float g = ytm_dsp_clampf(s->eq_db[b], -12.0f, 12.0f);
        d->cfg.eq_db[b] = g;
        if (b == 0) {
            ytm_biquad_lowshelf(&d->bands[b], d->sample_rate, YTM_EQ_FREQS[b], 0.70710678f, g);
        } else if (b == YTM_EQ_BANDS - 1) {
            ytm_biquad_highshelf(&d->bands[b], d->sample_rate, YTM_EQ_FREQS[b], 0.70710678f, g);
        } else {
            ytm_biquad_peaking(&d->bands[b], d->sample_rate, YTM_EQ_FREQS[b], 1.41421356f, g);
        }
        if (d->bands[b].active) any_active = 1;
    }
    d->eq_active = any_active;
    d->target_gain = d->cfg.muted ? 0.0f : ((float)d->cfg.volume_pct / 100.0f);
}

static inline void ytm_dsp_init(struct ytm_dsp *d, float sample_rate) {
    memset(d, 0, sizeof(*d));
    d->sample_rate = (sample_rate > 0.0f) ? sample_rate : 48000.0f;
    struct ytm_dsp_settings def;
    memset(&def, 0, sizeof(def));
    def.volume_pct = 100;
    ytm_dsp_apply_settings(d, &def);
    d->cur_gain = 1.0f;
}

static inline void ytm_dsp_reset_state(struct ytm_dsp *d) {
    for (int b = 0; b < YTM_EQ_BANDS; ++b) {
        ytm_biquad_reset(&d->bands[b]);
    }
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
                for (int b = 0; b < YTM_EQ_BANDS; ++b) {
                    if (d->bands[b].active) {
                        l = ytm_biquad_step(&d->bands[b], 0, l);
                        r = ytm_biquad_step(&d->bands[b], 1, r);
                    }
                }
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
