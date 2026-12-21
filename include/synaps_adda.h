#ifndef SYNAPS_ADDA_H
#define SYNAPS_ADDA_H

#include <math.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct synaps_adda_cfg {
    float drive;        /* >= 1.0f */
    float dc_cutoff_hz; /* z. B. 20.0f */
    float bit_depth;    /* 0.0f = aus */
    float mix;          /* 0.0f = Bypass, 1.0f = aktiv */
} synaps_adda_cfg_t;

typedef struct synaps_adda_state {
    double sr;
    float dc_x1;
    float dc_y1;
    float hold_sample;
    float hold_phase;
} synaps_adda_state_t;

static inline void synaps_adda_reset(synaps_adda_state_t* s, double sample_rate) {
    if (!s) return;
    s->sr = (sample_rate > 1.0) ? sample_rate : 48000.0;
    s->dc_x1 = 0.0f;
    s->dc_y1 = 0.0f;
    s->hold_sample = 0.0f;
    s->hold_phase = 0.0f;
}

static inline float synaps_adda_process_sample(
    synaps_adda_state_t* s,
    const synaps_adda_cfg_t* cfg,
    float x,
    float downsample_ratio
) {
    if (!s || !cfg) return x;
    if (!isfinite(x)) return 0.0f;

    float mix = cfg->mix;
    if (mix < 0.0f) mix = 0.0f;
    if (mix > 1.0f) mix = 1.0f;
    if (mix <= 1e-6f) return x;

    float out = x;

    if (downsample_ratio > 1.0f) {
        s->hold_phase += 1.0f / downsample_ratio;
        if (s->hold_phase >= 1.0f) {
            s->hold_phase -= floorf(s->hold_phase);
            s->hold_sample = out;
        }
        out = s->hold_sample;
    }

    float drive = (cfg->drive < 1.0f) ? 1.0f : cfg->drive;
    if (drive > 1.0001f) {
        float norm = tanhf(drive);
        out = (fabsf(norm) > 1e-6f) ? (tanhf(out * drive) / norm) : tanhf(out * drive);
    }

    if (cfg->bit_depth >= 4.0f && cfg->bit_depth < 24.0f) {
        float levels = powf(2.0f, cfg->bit_depth - 1.0f);
        out = roundf(out * levels) / levels;
    }

    float fc = (cfg->dc_cutoff_hz < 1.0f) ? 20.0f : cfg->dc_cutoff_hz;
    double r = exp(-2.0 * 3.14159265358979323846 * (double)fc / s->sr);
    float y = out - s->dc_x1 + (float)r * s->dc_y1;
    if (!isfinite(y)) {
        synaps_adda_reset(s, s->sr);
        return 0.0f;
    }
    s->dc_x1 = out;
    s->dc_y1 = y;

    return (1.0f - mix) * x + mix * y;
}

#ifdef __cplusplus
}
#endif

#endif /* SYNAPS_ADDA_H */
