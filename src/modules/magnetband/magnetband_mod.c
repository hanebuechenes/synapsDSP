#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MB_TWO_PI 6.28318530717958647692f
#define MB_DEFAULT_SEED 1337ULL
#define MB_MAX_TAPE_SEC 1.50f

typedef enum mb_param_idx {
    PARAM_TONE_HZ = 0,
    PARAM_WOW_FLT,
    PARAM_SAT_DRIVE,
    PARAM_HISS_LP,
    PARAM_HISS_AMT,
    PARAM_FLUTTER_SPD,
    PARAM_LOOP_FB,
    PARAM_LOOP_SP,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} mb_param_idx_t;

typedef struct mb_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float wow_phase;
    float flutter_phase;
    float drone_phase;
    float slow_phase;

    float splice_env;
    float splice_az;
    float splice_el;

    float lp_l;
    float lp_r;

    float* tape_l;
    float* tape_r;
    uint32_t tape_len;
    uint32_t tape_idx;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} mb_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "tone_hz",     "Tone Hz",     "Hz", "Tape",   65.0f,  440.0f,  130.0f,  1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "wow_flt",     "Wow Flt",     "",   "Tape",   0.0f,   1.0f,    0.48f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "sat_drive",   "Sat Drive",   "",   "Tape",   0.0f,   1.0f,    0.52f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "hiss_lp",     "Hiss LP",     "Hz", "Filter", 400.0f, 4200.0f, 2100.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "hiss_amt",    "Hiss Amt",    "",   "Tape",   0.0f,   1.0f,    0.42f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "flutter_spd", "Flutter Spd", "",   "Tape",   0.0f,   1.0f,    0.46f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "loop_fb",     "Loop FB",     "",   "Loop",   0.0f,   1.0f,    0.40f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "loop_sp",     "Loop Sp",     "",   "Loop",   0.0f,   1.0f,    0.62f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "stereo_w",    "Stereo W",    "",   "Space",  0.0f,   1.0f,    0.75f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",       "Level",       "",   "Output", 0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MB_TWO_PI);
    if (x < 0.0f) x += MB_TWO_PI;
    return x;
}

static float soft_clip(float x, float lim) {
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

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(mb_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(mb_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static float rng_range(mb_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static void mb_trigger_splice(mb_inst_t* inst, float strength) {
    inst->splice_env = clampf(fmaxf(inst->splice_env * 0.35f, strength * rng_range(inst, 0.70f, 1.25f)), 0.25f, 1.0f);
    inst->splice_az = rng_range(inst, -0.95f, 0.95f);
    inst->splice_el = rng_range(inst, -0.80f, 0.80f);
}

static synaps_dsp_status_t mb_realloc_tape(mb_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)MB_MAX_TAPE_SEC) + 128u;
    if (len < 24576u) len = 24576u;

    float* tl = (float*)calloc((size_t)len, sizeof(float));
    float* tr = (float*)calloc((size_t)len, sizeof(float));
    if (!tl || !tr) {
        free(tl);
        free(tr);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->tape_l);
    free(inst->tape_r);
    inst->tape_l = tl;
    inst->tape_r = tr;
    inst->tape_len = len;
    inst->tape_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void mb_reset_state(mb_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : MB_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->wow_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
    inst->flutter_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
    inst->drone_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
    inst->slow_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));

    inst->splice_env = 0.0f;
    inst->splice_az = rng_signed(inst) * 0.8f;
    inst->splice_el = rng_signed(inst) * 0.7f;

    inst->lp_l = 0.0f;
    inst->lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    inst->tape_idx = 0u;
    if (inst->tape_len > 0u) {
        if (inst->tape_l) memset(inst->tape_l, 0, (size_t)inst->tape_len * sizeof(float));
        if (inst->tape_r) memset(inst->tape_r, 0, (size_t)inst->tape_len * sizeof(float));
    }

    mb_trigger_splice(inst, 0.65f);
}

static synaps_dsp_status_t mb_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    mb_inst_t* inst = (mb_inst_t*)calloc(1, sizeof(mb_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (mb_realloc_tape(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    mb_reset_state(inst, MB_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void mb_destroy(synaps_dsp_instance_t* instance) {
    mb_inst_t* inst = (mb_inst_t*)instance;
    if (!inst) return;
    free(inst->tape_l);
    free(inst->tape_r);
    free(inst);
}

static synaps_dsp_status_t mb_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    mb_reset_state((mb_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mb_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mb_inst_t* inst = (mb_inst_t*)instance;
    if (mb_realloc_tape(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    mb_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void mb_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const mb_inst_t* inst = (const mb_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t mb_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t mb_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mb_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mb_inst_t* inst = (mb_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float mb_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const mb_inst_t* inst = (const mb_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t mb_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    mb_inst_t* inst = (mb_inst_t*)instance;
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

    uint32_t tape_len = inst->tape_len;
    float max_tap = (float)(tape_len - 32u);
    float smooth_coeff = clampf(MB_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->splice_env < 0.20f) {
            mb_trigger_splice(inst, rng_range(inst, 0.80f, 1.15f));
        }

        float tone_hz     = clampf(inst->smooth[PARAM_TONE_HZ]     * powf(2.0f, clampf(cv0 * 0.22f, -0.45f, 0.45f)), 65.0f, 440.0f);
        float wow_norm    = clampf(inst->smooth[PARAM_WOW_FLT]     + cv1 * 0.15f, 0.0f, 1.0f);
        float sat_norm    = clampf(inst->smooth[PARAM_SAT_DRIVE]   + cv2 * 0.15f, 0.0f, 1.0f);
        float hiss_lp_hz  = clampf(inst->smooth[PARAM_HISS_LP]     + cv0 * 240.0f, 400.0f, 4200.0f);
        float hiss_amt    = clampf(inst->smooth[PARAM_HISS_AMT]    + cv2 * 0.10f, 0.0f, 1.0f);
        float flutter_spd = clampf(inst->smooth[PARAM_FLUTTER_SPD] + cv1 * 0.12f, 0.0f, 1.0f);
        float loop_fb_n   = clampf(inst->smooth[PARAM_LOOP_FB]     + cv3 * 0.10f, 0.0f, 1.0f);
        float loop_norm   = clampf(inst->smooth[PARAM_LOOP_SP]     + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]       + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        inst->slow_phase    = wrap_two_pi(inst->slow_phase    + MB_TWO_PI * (0.012f + 0.050f * wow_norm + rng_signed(inst) * 0.004f) * inv_sr);
        inst->wow_phase     = wrap_two_pi(inst->wow_phase     + MB_TWO_PI * (0.400f + wow_norm * 2.200f) * inv_sr);
        inst->flutter_phase = wrap_two_pi(inst->flutter_phase + MB_TWO_PI * (4.000f + flutter_spd * 24.000f) * inv_sr);

        float slow_drift = sinf(inst->slow_phase);
        float wow_mod = sinf(inst->wow_phase) * (0.016f * wow_norm);
        float flt_mod = sinf(inst->flutter_phase) * (0.008f * (0.4f + 0.8f * flutter_spd) * wow_norm);

        float hz = clampf(tone_hz * (1.0f + wow_mod + flt_mod + 0.006f * slow_drift), 20.0f, 4000.0f);
        inst->drone_phase = wrap_two_pi(inst->drone_phase + MB_TWO_PI * hz * inv_sr);

        float splice_decay = expf(-inv_sr / 0.014f);
        inst->splice_env *= splice_decay;
        if (fabsf(inst->splice_env) < 1e-12f) inst->splice_env = 0.0f;

        float drive_gain = 1.0f + sat_norm * 2.4f;
        float raw = sinf(inst->drone_phase) * 0.34f + rng_signed(inst) * (0.015f + 0.075f * hiss_amt) * (0.4f + 0.6f * sat_norm) * rng_range(inst, 0.75f, 1.25f);
        float tape_sig = soft_clip(raw * drive_gain, 0.65f) * 0.35f;
        float splice = rng_signed(inst) * inst->splice_env * 0.25f * rng_range(inst, 0.7f, 1.2f);

        float az = clampf(inst->splice_az * (0.2f + stereo_norm * 0.95f), -1.0f, 1.0f);
        float elev = 1.0f + inst->splice_el * 0.12f * stereo_norm;
        int itd = (int)llroundf(az * (float)sr * 0.00075f);

        uint32_t off_l = (itd > 0) ? (uint32_t)itd : 0u;
        uint32_t off_r = (itd < 0) ? (uint32_t)(-itd) : 0u;
        float d_itd_l = inst->tape_l[(inst->tape_idx + tape_len - (off_l % tape_len)) % tape_len] * 0.14f;
        float d_itd_r = inst->tape_r[(inst->tape_idx + tape_len - (off_r % tape_len)) % tape_len] * 0.14f;

        float spread = 0.2f + 0.45f * stereo_norm;
        float s_l = ((tape_sig + splice) * (0.5f - spread * 0.5f) + d_itd_l) * elev;
        float s_r = ((tape_sig + splice) * (0.5f + spread * 0.5f) + d_itd_r) * (2.0f - elev);

        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.055f + 0.18f * loop_norm), 24.0f, max_tap);
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.088f + 0.24f * loop_norm), 24.0f, max_tap);
        float fb = clampf(0.12f + 0.20f * loop_norm + 0.30f * loop_fb_n, 0.0f, 0.62f);
        float wet = clampf(0.14f + 0.40f * loop_norm, 0.0f, 0.56f);
        float dry = 1.0f - 0.25f * wet;

        float d_l = inst->tape_l[(inst->tape_idx + tape_len - tap_l) % tape_len];
        float d_r = inst->tape_r[(inst->tape_idx + tape_len - tap_r) % tape_len];

        inst->tape_l[inst->tape_idx] = soft_clip(s_l * 0.46f + d_r * fb * 0.8f + d_l * fb * 0.2f, 0.66f);
        inst->tape_r[inst->tape_idx] = soft_clip(s_r * 0.46f + d_l * fb * 0.8f + d_r * fb * 0.2f, 0.66f);
        inst->tape_idx = (inst->tape_idx + 1u) % tape_len;

        float lp_alpha = clampf(MB_TWO_PI * (hiss_lp_hz * (0.85f + 0.3f * slow_drift)) * inv_sr, 0.02f, 0.80f);
        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_r = expf(-MB_TWO_PI * 20.0f * inv_sr);
        float dc_l = inst->lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : powf(clampf(level_norm, 0.0f, 1.0f), 0.72f) * 1.20f;
        out_l[i] = soft_clip(dc_l * out_gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_mb_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    mb_create,
    mb_destroy,
    mb_reset,
    mb_set_sample_rate,
    mb_get_io_spec,
    mb_get_param_count,
    mb_get_param_info,
    mb_set_param,
    mb_get_param,
    mb_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_mb_api;
}
