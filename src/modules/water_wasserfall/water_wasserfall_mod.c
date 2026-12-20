#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define WF_TWO_PI 6.28318530717958647692f
#define WF_DEFAULT_SEED 1337ULL
#define WF_MAX_BUBBLES 14u

typedef enum wf_param_idx {
    PARAM_POWER = 0,
    PARAM_SPRAY,
    PARAM_CHURN,
    PARAM_STEREO,
    PARAM_LEVEL,
    PARAM_COUNT
} wf_param_idx_t;

typedef struct wf_bubble {
    int active;
    float age;
    float dur;
    float f_start;
    float f_end;
    float amp;
    float pan;
    float harm;
    float phase;
} wf_bubble_t;

typedef struct wf_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float lp_deep;
    float lp_mid;
    float lp_spray;
    float ph_churn;
    float bub_acc;

    wf_bubble_t bubbles[WF_MAX_BUBBLES];
} wf_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "power",  "Power",  "", "Water",  0.0f, 1.0f, 0.60f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "spray",  "Spray",  "", "Water",  0.0f, 1.0f, 0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "churn",  "Churn",  "", "Water",  0.0f, 1.0f, 0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "stereo", "Stereo", "", "Space",  0.0f, 1.0f, 0.80f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",  "Level",  "", "Output", 0.0f, 1.0f, 0.78f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, WF_TWO_PI);
    if (x < 0.0f) x += WF_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float ax = fabsf(x);
    float knee = ceiling * 0.75f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = ceiling - knee;
    if (span <= 1e-6f) return sign * ceiling;
    return sign * (knee + span * (over / (over + span)));
}

static float lp_coeff(float cutoff_hz, double sr) {
    float fc = clampf(cutoff_hz, 10.0f, (float)(sr * 0.45));
    return clampf(1.0f - expf(-WF_TWO_PI * fc / (float)sr), 0.0005f, 0.95f);
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(wf_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(wf_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static void wf_spawn_bubble(wf_inst_t* inst, float power_norm, float spray_norm, float stereo_norm) {
    uint32_t slot = 0u;
    int found = 0;
    for (uint32_t b = 0u; b < WF_MAX_BUBBLES; ++b) {
        if (!inst->bubbles[b].active) {
            slot = b;
            found = 1;
            break;
        }
    }
    if (!found) {
        float max_age = -1.0f;
        for (uint32_t b = 0u; b < WF_MAX_BUBBLES; ++b) {
            if (inst->bubbles[b].age > max_age) {
                max_age = inst->bubbles[b].age;
                slot = b;
            }
        }
    }

    float f_start = 95.0f + rng01(inst) * 340.0f * (0.7f + spray_norm * 0.6f);
    wf_bubble_t* bub = &inst->bubbles[slot];
    memset(bub, 0, sizeof(*bub));
    bub->active = 1;
    bub->age = 0.0f;
    bub->dur = 0.015f + rng01(inst) * 0.045f;
    bub->f_start = f_start;
    bub->f_end = f_start * (1.06f + rng01(inst) * 0.16f);
    bub->amp = (0.045f + rng01(inst) * 0.065f) * (0.6f + 0.5f * power_norm);
    bub->pan = clampf(0.5f + rng_signed(inst) * (0.30f + stereo_norm * 0.42f), 0.05f, 0.95f);
    bub->harm = 0.06f;
    bub->phase = wrap_two_pi(rng01(inst) * WF_TWO_PI);
}

static void wf_reset_state(wf_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : WF_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->lp_deep = 0.0f;
    inst->lp_mid = 0.0f;
    inst->lp_spray = 0.0f;
    inst->ph_churn = wrap_two_pi(rng01(inst) * WF_TWO_PI);
    inst->bub_acc = 0.0f;

    for (uint32_t b = 0u; b < WF_MAX_BUBBLES; ++b) {
        memset(&inst->bubbles[b], 0, sizeof(wf_bubble_t));
    }

    for (uint32_t k = 0u; k < 5u; ++k) {
        wf_spawn_bubble(inst, inst->params[PARAM_POWER], inst->params[PARAM_SPRAY], inst->params[PARAM_STEREO]);
    }
}

static synaps_dsp_status_t wf_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    wf_inst_t* inst = (wf_inst_t*)calloc(1, sizeof(wf_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    wf_reset_state(inst, WF_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void wf_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t wf_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    wf_reset_state((wf_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t wf_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    wf_inst_t* inst = (wf_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    wf_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void wf_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const wf_inst_t* inst = (const wf_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t wf_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t wf_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t wf_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    wf_inst_t* inst = (wf_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float wf_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const wf_inst_t* inst = (const wf_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t wf_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                wf_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                wf_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                wf_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    wf_inst_t* inst = (wf_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float smooth_coeff = clampf(WF_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if (cv2 > 0.85f && rng01(inst) < 0.05f) {
            for (uint32_t k = 0u; k < 4u; ++k) {
                wf_spawn_bubble(inst, inst->smooth[PARAM_POWER], inst->smooth[PARAM_SPRAY], inst->smooth[PARAM_STEREO]);
            }
        }

        float p_power  = clampf(0.30f + clampf(inst->smooth[PARAM_POWER] + cv0 * 0.25f, 0.0f, 1.0f) * 0.65f, 0.10f, 0.98f);
        float p_spray  = clampf(0.15f + clampf(inst->smooth[PARAM_SPRAY] + cv1 * 0.25f, 0.0f, 1.0f) * 0.65f, 0.05f, 0.95f);
        float p_churn  = clampf(0.20f + clampf(inst->smooth[PARAM_CHURN] + cv2 * 0.25f, 0.0f, 1.0f) * 0.60f, 0.05f, 0.90f);
        float p_stereo = clampf(0.50f + clampf(inst->smooth[PARAM_STEREO] + cv3 * 0.20f, 0.0f, 1.0f) * 0.45f, 0.10f, 1.00f);
        float p_level  = clampf(inst->smooth[PARAM_LEVEL] + cv3 * 0.05f, 0.0f, 1.0f);
        if (p_level <= 0.005f) p_level = 0.0f;

        inst->ph_churn = wrap_two_pi(inst->ph_churn + WF_TWO_PI * (0.25f + p_churn * 0.65f) * inv_sr);
        float churn_env = 0.82f + 0.18f * sinf(inst->ph_churn);

        float n = rng_signed(inst);
        inst->lp_deep  += lp_coeff(130.0f  + p_power * 90.0f,   sr) * (n - inst->lp_deep);
        inst->lp_mid   += lp_coeff(680.0f  + p_power * 520.0f,  sr) * (n - inst->lp_mid);
        inst->lp_spray += lp_coeff(2400.0f + p_spray * 1800.0f, sr) * (n - inst->lp_spray);

        float bed =
            inst->lp_deep * (0.28f + p_power * 0.25f) +
            (inst->lp_mid - inst->lp_deep) * (0.16f + p_power * 0.16f) +
            (inst->lp_spray - inst->lp_mid) * p_spray * 0.14f;

        inst->bub_acc += (12.0f + p_power * 26.0f) * churn_env * inv_sr;
        while (inst->bub_acc >= 1.0f) {
            inst->bub_acc -= 1.0f;
            if (rng01(inst) < 0.65f) {
                wf_spawn_bubble(inst, p_power, p_spray, p_stereo);
            }
        }

        float bub_l = 0.0f;
        float bub_r = 0.0f;
        for (uint32_t b = 0u; b < WF_MAX_BUBBLES; ++b) {
            wf_bubble_t* bub = &inst->bubbles[b];
            if (!bub->active) continue;
            if (bub->age >= bub->dur) {
                bub->active = 0;
                continue;
            }
            float u = clampf(bub->age / ((bub->dur > 1e-4f) ? bub->dur : 1e-4f), 0.0f, 1.0f);
            float freq = bub->f_start + (bub->f_end - bub->f_start) * u;
            float env = sinf(u * (float)M_PI);
            env *= env;

            bub->phase = wrap_two_pi(bub->phase + WF_TWO_PI * freq * inv_sr);
            float s = (sinf(bub->phase) + bub->harm * sinf(bub->phase * 2.0f)) * bub->amp * env;

            float pan_eff = clampf(0.5f + (bub->pan - 0.5f) * p_stereo, 0.0f, 1.0f);
            bub_l += s * (1.0f - pan_eff);
            bub_r += s * pan_eff;

            bub->age += inv_sr;
        }

        float gain = (p_level <= 0.01f) ? 0.0f : powf(clampf(p_level, 0.0f, 1.0f), 0.72f) * 1.65f;
        out_l[i] = soft_clip((bed * 0.92f + bub_l) * gain, 0.90f);
        out_r[i] = soft_clip((bed * 1.08f + bub_r) * gain, 0.90f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_wf_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    wf_create,
    wf_destroy,
    wf_reset,
    wf_set_sample_rate,
    wf_get_io_spec,
    wf_get_param_count,
    wf_get_param_info,
    wf_set_param,
    wf_get_param,
    wf_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_wf_api;
}
