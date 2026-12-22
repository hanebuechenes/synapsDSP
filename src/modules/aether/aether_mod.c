#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define AE_TWO_PI 6.28318530717958647692f
#define AE_DEFAULT_SEED 1256665523ULL
#define AE_MAX_ROOM_SEC 1.85f

typedef enum ae_param_idx {
    PARAM_AURORA_HZ = 0,
    PARAM_WHISTLER,
    PARAM_SOLAR_WND,
    PARAM_SHIMMER,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} ae_param_idx_t;

typedef struct ae_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float lp_sub1;
    float lp_sub2;
    float lp_mid;
    float lp_hi;

    float ph_breath_a;
    float ph_breath_b;
    float surge_env;
    float surge_timer;

    float aur_az;
    float aur_el;
    float aur_dist;
    float wnd_az;
    float wnd_el;
    float wnd_dist;
    float shim_az;
    float shim_el;
    float shim_dist;

    float* room_l;
    float* room_r;
    uint32_t room_len;
    uint32_t room_idx;

    float lp_out_l;
    float lp_out_r;
    float dc_x_l;
    float dc_y_l;
    float dc_x_r;
    float dc_y_r;
} ae_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "aurora_hz", "Aurora Hz", "Hz", "Core",    90.0f, 520.0f, 174.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "whistler",  "Whistler",  "",   "Aether",   0.0f,   1.0f,   0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "solar_wnd", "Solar Wnd", "",   "Aether",   0.0f,   1.0f,   0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "shimmer",   "Shimmer",   "",   "Aether",   0.0f,   1.0f,   0.60f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "space",     "Space",     "",   "Space",    0.0f,   1.0f,   0.70f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo_w",  "Stereo W",  "",   "Space",    0.0f,   1.0f,   0.85f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",     "Level",     "",   "Output",   0.0f,   1.0f,   0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, AE_TWO_PI);
    if (x < 0.0f) x += AE_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float a = fabsf(x);
    float k = lim * 0.74f;
    if (a <= k) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = a - k;
    float span = lim - k;
    if (span <= 1e-6f) return sign * lim;
    return sign * (k + span * (over / (over + span * 1.05f)));
}

static float lp_coeff(float cutoff_hz, double sr) {
    float f = clampf(cutoff_hz, 10.0f, (float)(sr * 0.45));
    float c = 1.0f - expf(-AE_TWO_PI * f / (float)sr);
    return clampf(c, 0.0005f, 0.95f);
}

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(ae_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(ae_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(ae_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void spatial_3d_gains(float az, float el, float dist, float stereo_w, float* out_gl, float* out_gr) {
    float a = clampf(az * (0.25f + 0.75f * stereo_w), -1.0f, 1.0f);
    float e = clampf(el, -1.0f, 1.0f);
    float d = clampf(dist, 0.1f, 1.0f);
    float pan = clampf(0.5f + 0.46f * a, 0.02f, 0.98f);
    float atten = 1.0f / (0.65f + d * 0.75f);
    float elev_l = 1.0f + e * 0.12f * stereo_w;
    float elev_r = 1.0f - e * 0.12f * stereo_w;
    *out_gl = cosf(pan * (float)M_PI * 0.5f) * atten * elev_l;
    *out_gr = sinf(pan * (float)M_PI * 0.5f) * atten * elev_r;
}

static void ae_trigger_surge(ae_inst_t* inst, float boost) {
    float b = clampf(boost, 0.2f, 1.35f);
    float next_env = 0.95f * b;
    if (next_env > inst->surge_env) {
        inst->surge_env = next_env;
    }
    inst->surge_env = clampf(inst->surge_env, 0.0f, 1.35f);
    inst->shim_az = clampf(inst->shim_az + rng_signed(inst) * 0.7f, -0.95f, 0.95f);
    inst->shim_el = clampf(inst->shim_el + rng_signed(inst) * 0.5f, -0.5f, 0.9f);
    inst->shim_dist = rng_range(inst, 0.25f, 0.95f);
    inst->wnd_az = clampf(inst->wnd_az + rng_signed(inst) * 0.4f, -0.9f, 0.9f);
}

static synaps_dsp_status_t ae_realloc_room(ae_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)AE_MAX_ROOM_SEC);
    if (len < 48000u) len = 48000u;

    float* nl = (float*)calloc((size_t)len, sizeof(float));
    float* nr = (float*)calloc((size_t)len, sizeof(float));
    if (!nl || !nr) {
        free(nl);
        free(nr);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->room_l);
    free(inst->room_r);
    inst->room_l = nl;
    inst->room_r = nr;
    inst->room_len = len;
    inst->room_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void ae_reset_state(ae_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : AE_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->lp_sub1 = 0.0f;
    inst->lp_sub2 = 0.0f;
    inst->lp_mid = 0.0f;
    inst->lp_hi = 0.0f;

    inst->ph_breath_a = wrap_two_pi(rng_range(inst, 0.0f, AE_TWO_PI));
    inst->ph_breath_b = wrap_two_pi(rng_range(inst, 0.0f, AE_TWO_PI));
    inst->surge_env = 0.0f;
    inst->surge_timer = rng_range(inst, 2.2f, 6.0f);

    inst->aur_az = -0.35f;
    inst->aur_el = -0.45f;
    inst->aur_dist = 0.65f;
    inst->wnd_az = 0.40f;
    inst->wnd_el = 0.05f;
    inst->wnd_dist = 0.50f;
    inst->shim_az = 0.20f;
    inst->shim_el = 0.65f;
    inst->shim_dist = 0.75f;

    inst->room_idx = 0u;
    if (inst->room_l && inst->room_len > 0u) {
        memset(inst->room_l, 0, (size_t)inst->room_len * sizeof(float));
    }
    if (inst->room_r && inst->room_len > 0u) {
        memset(inst->room_r, 0, (size_t)inst->room_len * sizeof(float));
    }

    inst->lp_out_l = 0.0f;
    inst->lp_out_r = 0.0f;
    inst->dc_x_l = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_r = 0.0f;

    ae_trigger_surge(inst, 0.95f);
}

static synaps_dsp_status_t ae_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    ae_inst_t* inst = (ae_inst_t*)calloc(1, sizeof(ae_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (ae_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    ae_reset_state(inst, AE_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void ae_destroy(synaps_dsp_instance_t* instance) {
    ae_inst_t* inst = (ae_inst_t*)instance;
    if (!inst) return;
    free(inst->room_l);
    free(inst->room_r);
    free(inst);
}

static synaps_dsp_status_t ae_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ae_reset_state((ae_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ae_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ae_inst_t* inst = (ae_inst_t*)instance;
    if (ae_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    ae_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void ae_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const ae_inst_t* inst = (const ae_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t ae_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t ae_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ae_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ae_inst_t* inst = (ae_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float ae_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const ae_inst_t* inst = (const ae_inst_t*)instance;
    return inst->params[index];
}

static void ae_handle_event(ae_inst_t* inst, const synaps_dsp_event_t* ev) {
    if (!ev) return;
    if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON) {
        if (ev->data2 != 0) {
            float vel_boost = 0.65f + 0.50f * clampf((float)ev->data2 / 127.0f, 0.0f, 1.0f);
            ae_trigger_surge(inst, vel_boost);
        }
    } else if (ev->type == SYNAPS_DSP_EVENT_GATE) {
        if (ev->value > 0.5f || ev->data1 != 0) {
            ae_trigger_surge(inst, 0.95f);
        }
    } else if (ev->type == SYNAPS_DSP_EVENT_CC) {
        float norm = clampf(ev->value, 0.0f, 1.0f);
        if (ev->data1 == 1) {
            inst->params[PARAM_SOLAR_WND] = norm;
        } else if (ev->data1 == 74) {
            inst->params[PARAM_AURORA_HZ] = g_params[PARAM_AURORA_HZ].min_val +
                norm * (g_params[PARAM_AURORA_HZ].max_val - g_params[PARAM_AURORA_HZ].min_val);
        }
    }
}

static synaps_dsp_status_t ae_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ae_inst_t* inst = (ae_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float block_sec = (float)frames * inv_sr;

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float cfg_aurora_hz = clampf(inst->params[PARAM_AURORA_HZ], 90.0f, 520.0f);
    float cfg_whistler  = clampf(inst->params[PARAM_WHISTLER], 0.0f, 1.0f);
    float cfg_solar_wnd = clampf(inst->params[PARAM_SOLAR_WND], 0.0f, 1.0f);
    float cfg_shimmer   = clampf(inst->params[PARAM_SHIMMER], 0.0f, 1.0f);
    float cfg_space     = clampf(inst->params[PARAM_SPACE], 0.0f, 1.0f);
    float cfg_stereo_w  = clampf(inst->params[PARAM_STEREO_W], 0.0f, 1.0f);

    inst->surge_timer -= block_sec * (0.45f + cfg_solar_wnd * 0.75f + cfg_shimmer * 0.5f) * rng_range(inst, 0.75f, 1.35f);
    if (inst->surge_timer <= 0.0f) {
        if (rng01(inst) < 0.72f) {
            float b = rng_range(inst, 0.35f, 0.95f) * (0.35f + cfg_solar_wnd * 0.5f + cfg_shimmer * 0.5f);
            float next_env = clampf(b, 0.0f, 1.25f);
            if (next_env > inst->surge_env) {
                inst->surge_env = next_env;
            }
        }
        inst->wnd_az = clampf(inst->wnd_az + rng_signed(inst) * 0.45f, -0.9f, 0.9f);
        inst->shim_az = clampf(inst->shim_az + rng_signed(inst) * 0.55f, -0.95f, 0.95f);
        inst->surge_timer = rng_range(inst, 1.6f, 5.2f) / (0.65f + cfg_solar_wnd * 0.6f);
    }

    float f_scale = clampf(cfg_aurora_hz / 174.0f, 0.5f, 2.5f);
    float f_scale_sqrt = sqrtf(f_scale);
    float c_sub = lp_coeff(clampf((75.0f + cfg_aurora_hz * 0.25f + cfg_solar_wnd * 55.0f) * f_scale_sqrt, 55.0f, 260.0f), sr);
    float c_mid = lp_coeff(clampf((280.0f + cfg_solar_wnd * 1100.0f + cfg_aurora_hz * 0.6f) * f_scale_sqrt, 180.0f, 2600.0f), sr);
    float c_hi  = lp_coeff(clampf((1500.0f + cfg_shimmer * 2400.0f + cfg_whistler * 1400.0f) * f_scale_sqrt, 900.0f, 5200.0f), sr);
    float c_out = lp_coeff(clampf(1600.0f + cfg_shimmer * 2200.0f + cfg_whistler * 1100.0f, 750.0f, 5400.0f), sr);

    uint32_t room_len = inst->room_len;
    float max_tap = (float)(room_len - 64u);
    uint32_t tap_el = (uint32_t)clampf((float)sr * (0.05f + cfg_space * 0.14f), 32.0f, max_tap);
    uint32_t tap_er = (uint32_t)clampf((float)sr * (0.08f + cfg_space * 0.19f), 32.0f, max_tap);
    uint32_t tap_ll = (uint32_t)clampf((float)sr * (0.42f + cfg_space * 0.75f), 120.0f, max_tap);
    uint32_t tap_lr = (uint32_t)clampf((float)sr * (0.64f + cfg_space * 0.95f), 120.0f, max_tap);

    float fb = clampf(0.15f + cfg_space * 0.30f, 0.0f, 0.48f);
    float wet = clampf(0.15f + cfg_space * 0.35f, 0.0f, 0.50f);
    float dry = 1.0f - 0.15f * wet;

    float g_aur_l = 0.0f, g_aur_r = 0.0f;
    float g_wnd_l = 0.0f, g_wnd_r = 0.0f;
    float g_shim_l = 0.0f, g_shim_r = 0.0f;
    spatial_3d_gains(inst->aur_az, inst->aur_el, inst->aur_dist, cfg_stereo_w, &g_aur_l, &g_aur_r);
    spatial_3d_gains(inst->wnd_az, inst->wnd_el, inst->wnd_dist, cfg_stereo_w, &g_wnd_l, &g_wnd_r);
    spatial_3d_gains(inst->shim_az, inst->shim_el, inst->shim_dist, cfg_stereo_w, &g_shim_l, &g_shim_r);

    float param_smooth_coeff = clampf(AE_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float surge_decay = expf(-inv_sr / 0.75f);
    float dc_r = expf(-AE_TWO_PI * 20.0f * inv_sr);

    uint32_t ev_idx = 0u;

    for (uint32_t i = 0u; i < frames; ++i) {
        while (ctx->events && ev_idx < ctx->num_events && ctx->events[ev_idx].sample_offset <= i) {
            ae_handle_event(inst, &ctx->events[ev_idx]);
            ev_idx++;
        }

        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * param_smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float aurora_hz  = clampf(inst->smooth[PARAM_AURORA_HZ] + cv0 * 55.0f, 90.0f, 520.0f);
        float whistler   = clampf(inst->smooth[PARAM_WHISTLER]  + cv2 * 0.16f, 0.0f, 1.0f);
        float solar_wnd  = clampf(inst->smooth[PARAM_SOLAR_WND] + cv1 * 0.18f, 0.0f, 1.0f);
        float shimmer    = clampf(inst->smooth[PARAM_SHIMMER]   + cv2 * 0.16f, 0.0f, 1.0f);
        float space_mod  = clampf(inst->smooth[PARAM_SPACE]     + cv3 * 0.28f, 0.0f, 1.0f);
        float stereo_mod = clampf(inst->smooth[PARAM_STEREO_W]  + cv3 * 0.22f, 0.0f, 1.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        (void)space_mod;
        (void)stereo_mod;

        inst->surge_env *= surge_decay;

        float rate_a = 0.11f + solar_wnd * 0.22f;
        float rate_b = 0.07f + shimmer * 0.18f + whistler * 0.10f;
        inst->ph_breath_a = wrap_two_pi(inst->ph_breath_a + AE_TWO_PI * rate_a * inv_sr);
        inst->ph_breath_b = wrap_two_pi(inst->ph_breath_b + AE_TWO_PI * rate_b * inv_sr);

        float breath_a = 0.5f + 0.5f * sinf(inst->ph_breath_a + sinf(inst->ph_breath_a * 0.5f) * 0.8f);
        float breath_b = 0.5f + 0.5f * cosf(inst->ph_breath_b + cosf(inst->ph_breath_b * 0.5f) * 0.7f);

        float n_raw = rng_signed(inst);

        inst->lp_sub1 += c_sub * (n_raw - inst->lp_sub1);
        inst->lp_sub2 += c_sub * (inst->lp_sub1 - inst->lp_sub2);
        float sub_phase = fmodf(inst->ph_breath_a * (1.5f + aurora_hz * 0.04f), AE_TWO_PI);
        float sub_sig = (inst->lp_sub2 * 2.8f + sinf(sub_phase) * 0.25f) * (1.3f + 0.6f * breath_a);

        inst->lp_mid += c_mid * (n_raw - inst->lp_mid);
        float mid_band = (inst->lp_mid - inst->lp_sub1) * 2.9f;
        float wnd_sig = mid_band * (0.45f + solar_wnd * 0.75f + breath_b * 0.35f + inst->surge_env * 0.45f);

        inst->lp_hi += c_hi * (n_raw - inst->lp_hi);
        float hi_band = (n_raw - inst->lp_hi) * 1.35f + (inst->lp_hi - inst->lp_mid) * 1.05f;
        float shim_mod = (0.35f + 0.4f * breath_a * breath_b) * (whistler * 1.1f + shimmer * 1.1f + inst->surge_env * 0.7f);
        float shim_sig = hi_band * shim_mod * 0.85f;

        float src_l = soft_clip(sub_sig * g_aur_l + wnd_sig * g_wnd_l + shim_sig * g_shim_l, 0.90f);
        float src_r = soft_clip(sub_sig * g_aur_r + wnd_sig * g_wnd_r + shim_sig * g_shim_r, 0.90f);

        float e_l = inst->room_l[(inst->room_idx + room_len - tap_el) % room_len];
        float e_r = inst->room_r[(inst->room_idx + room_len - tap_er) % room_len];
        float l_l = inst->room_l[(inst->room_idx + room_len - tap_ll) % room_len];
        float l_r = inst->room_r[(inst->room_idx + room_len - tap_lr) % room_len];

        float refl_l = e_l * 0.42f + l_l * 0.58f;
        float refl_r = e_r * 0.42f + l_r * 0.58f;

        inst->room_l[inst->room_idx] = soft_clip(src_l * 0.48f + refl_r * fb * 0.65f + refl_l * fb * 0.35f, 0.90f);
        inst->room_r[inst->room_idx] = soft_clip(src_r * 0.48f + refl_l * fb * 0.65f + refl_r * fb * 0.35f, 0.90f);
        inst->room_idx = (inst->room_idx + 1u) % room_len;

        float mix_l = src_l * dry + refl_l * wet;
        float mix_r = src_r * dry + refl_r * wet;

        inst->lp_out_l += c_out * (mix_l - inst->lp_out_l);
        inst->lp_out_r += c_out * (mix_r - inst->lp_out_r);

        float ae_dc_r = dc_r * 0.990f;
        float dc_l = inst->lp_out_l - inst->dc_x_l + ae_dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_out_l;
        inst->dc_y_l = dc_l;
        float dc_r_val = inst->lp_out_r - inst->dc_x_r + ae_dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_out_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : (powf(level_norm, 0.74f) * 1.50f * 0.18f);
        out_l[i] = soft_clip((dc_l * 0.96f + dc_r_val * 0.04f) * out_gain, 0.78f);
        out_r[i] = soft_clip((dc_r_val * 0.96f - dc_l * 0.04f) * out_gain, 0.78f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_ae_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ae_create,
    ae_destroy,
    ae_reset,
    ae_set_sample_rate,
    ae_get_io_spec,
    ae_get_param_count,
    ae_get_param_info,
    ae_set_param,
    ae_get_param,
    ae_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_ae_api;
}
