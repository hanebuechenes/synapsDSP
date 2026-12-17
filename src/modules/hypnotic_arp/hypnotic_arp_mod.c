#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define HA_TWO_PI (6.28318530717958647692f)
#define HA_MAX_DLY_SEC 1.20f
#define HA_DEFAULT_SEED 1337ULL

typedef enum ha_param_idx {
    PARAM_ROOT_HZ = 0,
    PARAM_RATE_HZ = 1,
    PARAM_PATTERN = 2,
    PARAM_GATE = 3,
    PARAM_GLIDE = 4,
    PARAM_CUTOFF_HZ = 5,
    PARAM_RESO = 6,
    PARAM_ENV_AMT = 7,
    PARAM_DETUNE = 8,
    PARAM_ECHO_FB = 9,
    PARAM_STEREO_W = 10,
    PARAM_LEVEL = 11,
    PARAM_COUNT = 12
} ha_param_idx_t;

typedef struct ha_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float step_acc;
    uint32_t step_idx;
    int step_dir;

    float cur_hz;
    float target_hz;
    float gate_env;
    float declick_env;

    float ph_a;
    float ph_b;
    float ph_sub;
    float lfo_ph;

    float lp_l;
    float lp_r;
    float bp_l;
    float bp_r;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;

    float last_out_l;
    float last_out_r;
} ha_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "root_hz",    "Root Hz",    "Hz", "Arp",    55.0f,   440.0f,  110.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "rate_hz",    "Rate Hz",    "Hz", "Arp",    1.5f,    18.0f,   7.5f,   0.1f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  2u, "pattern",    "Pattern",    "",   "Arp",    0.0f,    3.0f,    0.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    {  3u, "gate",       "Gate",       "",   "Arp",    0.10f,   0.92f,   0.52f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "glide",      "Glide",      "",   "Voice",  0.0f,    1.0f,    0.28f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "cutoff_hz",  "Cutoff Hz",  "Hz", "Filter", 180.0f,  7200.0f, 1800.0f,10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  6u, "reso",       "Reso",       "",   "Filter", 0.0f,    0.90f,   0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "env_amt",    "Env Amt",    "",   "Filter", 0.0f,    1.0f,    0.65f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "detune",     "Detune",     "",   "Voice",  0.0f,    1.0f,    0.25f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "echo_fb",    "Echo FB",    "",   "Space",  0.0f,    0.82f,   0.44f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f,    1.0f,    0.68f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "level",      "Level",      "",   "Output", 0.0f,    1.0f,    0.72f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, HA_TWO_PI);
    if (x < 0.0f) x += HA_TWO_PI;
    return x;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float ax = fabsf(x);
    float knee = ceiling * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = ceiling - knee;
    if (span <= 1e-6f) return sign * ceiling;
    return sign * (knee + span * (over / (over + span)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(ha_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float dly_read(const float* buf, uint32_t cap, uint32_t widx, float delay_samples) {
    if (!buf || cap < 4u) return 0.0f;
    float d = clampf(delay_samples, 1.0f, (float)(cap - 3u));
    uint32_t di = (uint32_t)d;
    float frac = d - (float)di;
    uint32_t i0 = (widx + cap - di) % cap;
    uint32_t i1 = (i0 + cap - 1u) % cap;
    return buf[i0] + frac * (buf[i1] - buf[i0]);
}

static synaps_dsp_status_t ha_realloc_dly(ha_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)HA_MAX_DLY_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* dl = (float*)calloc((size_t)cap, sizeof(float));
    float* dr = (float*)calloc((size_t)cap, sizeof(float));
    if (!dl || !dr) {
        free(dl);
        free(dr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(inst->dly_l);
    free(inst->dly_r);
    inst->dly_l = dl;
    inst->dly_r = dr;
    inst->dly_cap = cap;
    inst->dly_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void ha_reset_state(ha_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : HA_DEFAULT_SEED;
    inst->rng_state = inst->seed;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }
    inst->step_acc = 0.0f;
    inst->step_idx = 0u;
    inst->step_dir = 1;
    inst->cur_hz = inst->params[PARAM_ROOT_HZ];
    inst->target_hz = inst->params[PARAM_ROOT_HZ];
    inst->gate_env = 0.25f;
    inst->declick_env = 1.0f;
    inst->ph_a = wrap_two_pi(rng01(inst) * HA_TWO_PI);
    inst->ph_b = wrap_two_pi(rng01(inst) * HA_TWO_PI);
    inst->ph_sub = wrap_two_pi(rng01(inst) * HA_TWO_PI);
    inst->lfo_ph = wrap_two_pi(rng01(inst) * HA_TWO_PI);
    inst->lp_l = inst->lp_r = 0.0f;
    inst->bp_l = inst->bp_r = 0.0f;
    inst->dc_x_l = inst->dc_x_r = 0.0f;
    inst->dc_y_l = inst->dc_y_r = 0.0f;
    inst->last_out_l = 0.0f;
    inst->last_out_r = 0.0f;
    inst->dly_idx = 0u;
    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));
}

static void ha_advance_step(ha_inst_t* inst, float root_hz, int pat, float vel) {
    static const float scale_ratios[8] = {
        1.00000f, 1.18921f, 1.33484f, 1.49831f,
        1.78180f, 2.00000f, 2.37841f, 2.66968f
    };
    uint32_t idx = 0u;
    if (pat == 0) {
        idx = inst->step_idx % 8u;
    } else if (pat == 1) {
        idx = 7u - (inst->step_idx % 8u);
    } else if (pat == 2) {
        idx = inst->step_idx % 8u;
        if ((inst->step_idx / 8u) % 2u == 1u) idx = 7u - idx;
    } else {
        uint32_t r = (uint32_t)(rng01(inst) * 7.999f);
        idx = r % 8u;
    }
    inst->step_idx = (inst->step_idx + 1u) % 64u;
    float hz = root_hz * scale_ratios[idx];
    inst->target_hz = clampf(hz, 36.0f, 3200.0f);
    inst->gate_env = clampf(0.45f + 0.55f * vel, 0.25f, 1.0f);
    inst->declick_env = 0.02f;
    inst->lp_l *= 0.65f;
    inst->lp_r *= 0.65f;
    inst->bp_l *= 0.65f;
    inst->bp_r *= 0.65f;
}

static synaps_dsp_status_t ha_create(double sample_rate,
                                     uint32_t max_block_size,
                                     synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ha_inst_t* inst = (ha_inst_t*)calloc(1, sizeof(ha_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (ha_realloc_dly(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    ha_reset_state(inst, HA_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void ha_destroy(synaps_dsp_instance_t* instance) {
    ha_inst_t* inst = (ha_inst_t*)instance;
    if (!inst) return;
    free(inst->dly_l);
    free(inst->dly_r);
    free(inst);
}

static synaps_dsp_status_t ha_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ha_reset_state((ha_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ha_set_sample_rate(synaps_dsp_instance_t* instance,
                                              double sample_rate,
                                              uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ha_inst_t* inst = (ha_inst_t*)instance;
    if (ha_realloc_dly(inst, sample_rate) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    ha_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void ha_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const ha_inst_t* inst = (const ha_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t ha_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t ha_get_param_info(const synaps_dsp_instance_t* instance,
                                             uint32_t index,
                                             synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ha_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ha_inst_t* inst = (ha_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float ha_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const ha_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t ha_process(synaps_dsp_instance_t* instance,
                                      const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ha_inst_t* inst = (ha_inst_t*)instance;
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

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if (ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) {
            ha_advance_step(inst, inst->params[PARAM_ROOT_HZ],
                            (int)lroundf(clampf(inst->params[PARAM_PATTERN], 0.0f, 3.0f)), 0.85f);
        } else if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f)) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float freq = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (freq > 440.0f) freq *= 0.5f;
                while (freq < 55.0f) freq *= 2.0f;
                inst->params[PARAM_ROOT_HZ] = clampf(freq, 55.0f, 440.0f);
            }
            ha_advance_step(inst, inst->params[PARAM_ROOT_HZ],
                            (int)lroundf(clampf(inst->params[PARAM_PATTERN], 0.0f, 3.0f)),
                            clampf((float)ev->data2 / 127.0f, 0.25f, 1.0f));
        }
    }

    float smooth_c = clampf(HA_TWO_PI * 28.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-HA_TWO_PI * 20.0f * inv_sr);
    float dc_c = 1.0f - expf(-HA_TWO_PI * 180.0f * inv_sr);
    uint32_t cap = inst->dly_cap;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_c;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float root_hz  = clampf(inst->smooth[PARAM_ROOT_HZ] * powf(2.0f, cv0 * 0.35f), 55.0f, 440.0f);
        float rate_hz  = clampf(inst->smooth[PARAM_RATE_HZ] * powf(2.0f, cv1 * 0.40f), 1.5f, 18.0f);
        int pat        = (int)lroundf(clampf(inst->smooth[PARAM_PATTERN], 0.0f, 3.0f));
        float gate_amt = clampf(inst->smooth[PARAM_GATE], 0.10f, 0.92f);
        float glide    = clampf(inst->smooth[PARAM_GLIDE], 0.0f, 1.0f);
        float cut_base = clampf(inst->smooth[PARAM_CUTOFF_HZ] * powf(2.0f, cv2 * 0.65f), 180.0f, 7200.0f);
        float reso     = clampf(inst->smooth[PARAM_RESO], 0.0f, 0.90f);
        float env_amt  = clampf(inst->smooth[PARAM_ENV_AMT] + cv2 * 0.12f, 0.0f, 1.0f);
        float detune   = clampf(inst->smooth[PARAM_DETUNE], 0.0f, 1.0f);
        float echo_fb  = clampf(inst->smooth[PARAM_ECHO_FB] + cv3 * 0.10f, 0.0f, 0.78f);
        float width    = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level    = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        inst->step_acc += rate_hz * inv_sr;
        if (inst->step_acc >= 1.0f) {
            inst->step_acc -= 1.0f;
            ha_advance_step(inst, root_hz, pat, 0.72f + 0.25f * rng01(inst));
        }

        float glide_tau = 0.004f + 0.095f * (glide * glide);
        float glide_a = 1.0f - expf(-inv_sr / glide_tau);
        inst->cur_hz += glide_a * (inst->target_hz - inst->cur_hz);

        float active = (inst->step_acc <= gate_amt) ? 1.0f : 0.12f;
        float env_a = 1.0f - expf(-inv_sr / (0.012f + 0.090f * gate_amt));
        inst->gate_env += env_a * (active - inst->gate_env);

        inst->declick_env += (1.0f - inst->declick_env) * dc_c;
        float dc_s = inst->declick_env * inst->declick_env;

        inst->lfo_ph = wrap_two_pi(inst->lfo_ph + HA_TWO_PI * 0.22f * inv_sr);
        float lfo = sinf(inst->lfo_ph);

        float det_ratio = powf(2.0f, ((0.5f + 0.5f * lfo) * (2.0f + 18.0f * detune)) / 1200.0f);
        inst->ph_a = wrap_two_pi(inst->ph_a + HA_TWO_PI * inst->cur_hz * inv_sr);
        inst->ph_b = wrap_two_pi(inst->ph_b + HA_TWO_PI * inst->cur_hz * det_ratio * inv_sr);
        inst->ph_sub = wrap_two_pi(inst->ph_sub + HA_TWO_PI * (inst->cur_hz * 0.5f) * inv_sr);

        float osc_a = sinf(inst->ph_a) + 0.42f * sinf(inst->ph_a * 2.0f) + 0.20f * sinf(inst->ph_a * 3.0f);
        float osc_b = sinf(inst->ph_b) + 0.38f * sinf(inst->ph_b * 2.0f) + 0.18f * sinf(inst->ph_b * 3.0f);
        float sub = sinf(inst->ph_sub) * 0.24f;

        float amp = (0.15f + 0.85f * inst->gate_env) * (0.35f + 0.65f * dc_s);
        float sig_l = (osc_a * 0.36f + osc_b * 0.26f + sub) * amp;
        float sig_r = (osc_b * 0.36f + osc_a * 0.26f + sub * 0.9f) * amp;

        float eff_cut = clampf(cut_base * (1.0f + env_amt * inst->gate_env * 2.4f + lfo * 0.10f), 120.0f, 8500.0f);
        float f_a = clampf(HA_TWO_PI * eff_cut * inv_sr, 0.005f, 0.68f);
        float fb_k = reso * 0.82f;

        inst->lp_l += f_a * ((sig_l - fb_k * inst->bp_l) - inst->lp_l);
        inst->bp_l += f_a * (inst->lp_l - inst->bp_l);
        inst->lp_r += f_a * ((sig_r - fb_k * inst->bp_r) - inst->lp_r);
        inst->bp_r += f_a * (inst->lp_r - inst->bp_r);

        float filt_l = soft_clip(inst->lp_l + reso * 0.22f * inst->bp_l, 0.72f);
        float filt_r = soft_clip(inst->lp_r + reso * 0.22f * inst->bp_r, 0.72f);

        float d_l = clampf((float)sr * 0.18f, 48.0f, (float)(cap - 16u));
        float d_r = clampf((float)sr * 0.27f, 48.0f, (float)(cap - 16u));
        float ech_l = dly_read(inst->dly_l, cap, inst->dly_idx, d_l);
        float ech_r = dly_read(inst->dly_r, cap, inst->dly_idx, d_r);

        float fb = clampf(echo_fb * 0.75f, 0.0f, 0.72f);
        inst->dly_l[inst->dly_idx] = soft_clip(filt_l * 0.50f + ech_r * fb, 0.78f);
        inst->dly_r[inst->dly_idx] = soft_clip(filt_r * 0.50f + ech_l * fb, 0.78f);
        inst->dly_idx = (inst->dly_idx + 1u) % cap;

        float mix_l = filt_l * 0.76f + ech_l * 0.36f;
        float mix_r = filt_r * 0.76f + ech_r * 0.36f;

        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * (0.30f + 1.30f * width);
        mix_l = mid + side;
        mix_r = mid - side;

        float dcl = mix_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = mix_l;
        inst->dc_y_l = dcl;
        float dcr = mix_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = mix_r;
        inst->dc_y_r = dcr;

        float gain = (level <= 0.005f) ? 0.0f : clampf(powf(level, 0.82f) * 0.88f, 0.0f, 0.92f);
        float yl = soft_clip(dcl * gain, 0.65f);
        float yr = soft_clip(dcr * gain, 0.65f);

        float max_step = 0.075f;
        float prev_l = (i > 0u) ? out_l[i - 1u] : inst->last_out_l;
        float prev_r = (i > 0u) ? out_r[i - 1u] : inst->last_out_r;
        yl = clampf(yl, prev_l - max_step, prev_l + max_step);
        yr = clampf(yr, prev_r - max_step, prev_r + max_step);

        out_l[i] = yl;
        out_r[i] = yr;
        inst->last_out_l = yl;
        inst->last_out_r = yr;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_ha_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ha_create,
    ha_destroy,
    ha_reset,
    ha_set_sample_rate,
    ha_get_io_spec,
    ha_get_param_count,
    ha_get_param_info,
    ha_set_param,
    ha_get_param,
    ha_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_ha_api;
}
