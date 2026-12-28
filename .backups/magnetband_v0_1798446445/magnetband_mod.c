#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MB_TWO_PI (6.28318530717958647692f)
#define MB_HALF_PI (1.57079632679489661923f)
#define MB_HEAD_RADIUS_M (0.0875f)
#define MB_SOUND_SPEED_MPS (343.0f)
#define MB_DEFAULT_SEED 1337ULL
#define MB_MAX_TAPE_SEC 1.60f

typedef enum mb_param_idx {
    PARAM_TONE_HZ = 0,
    PARAM_WOW_FLT = 1,
    PARAM_FLUTTER_SPD = 2,
    PARAM_SAT_DRIVE = 3,
    PARAM_HISS_LP = 4,
    PARAM_HISS_AMT = 5,
    PARAM_TAPE_STAGE = 6,
    PARAM_SPLICE = 7,
    PARAM_DRIFT = 8,
    PARAM_LOOP_FB = 9,
    PARAM_LOOP_SP = 10,
    PARAM_STEREO_W = 11,
    PARAM_LEVEL = 12,
    PARAM_COUNT = 13
} mb_param_idx_t;

typedef struct mb_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];
    float prev_splice_param;

    float wow_phase;
    float flutter_phase;
    float drone_phase;
    float sub_phase;
    float head2_phase;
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
    {  0u, "tone_hz",     "Tone Hz",     "Hz", "Tape",   65.0f,  440.0f,  130.0f,  1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "wow_flt",     "Wow Flt",     "",   "Tape",   0.0f,   1.0f,    0.48f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "flutter_spd", "Flutter Spd", "",   "Tape",   0.0f,   1.0f,    0.46f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "sat_drive",   "Sat Drive",   "",   "Tape",   0.0f,   1.0f,    0.52f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "hiss_lp",     "Hiss LP",     "Hz", "Filter", 400.0f, 4200.0f, 2100.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  5u, "hiss_amt",    "Hiss Amt",    "",   "Tape",   0.0f,   1.0f,    0.42f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "tape_stage",  "Tape Stage",  "",   "Tape",   0.0f,   3.0f,    1.0f,    1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    {  7u, "splice",      "Splice",      "",   "Tape",   0.0f,   1.0f,    0.25f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "drift",       "Drift",       "",   "Tape",   0.0f,   1.0f,    0.35f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "loop_fb",     "Loop FB",     "",   "Loop",   0.0f,   1.0f,    0.40f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "loop_sp",     "Loop Sp",     "",   "Loop",   0.0f,   1.0f,    0.62f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "stereo_w",    "Stereo W",    "",   "Space",  0.0f,   1.0f,    0.75f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 12u, "level",       "Level",       "",   "Output", 0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MB_TWO_PI);
    if (x < 0.0f) x += MB_TWO_PI;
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

static inline float rng01(mb_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float rng_signed(mb_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static inline float rng_range(mb_inst_t* inst, float lo, float hi) {
    return lo + rng01(inst) * (hi - lo);
}

static inline float tap_read_linear(const float* buf, uint32_t cap, uint32_t write_idx, float delay_samples) {
    if (!buf || cap < 4u) return 0.0f;
    float max_d = (float)(cap - 3u);
    float d = clampf(delay_samples, 1.0f, max_d);
    uint32_t d_int = (uint32_t)d;
    float frac = d - (float)d_int;
    uint32_t idx0 = (write_idx + cap - d_int) % cap;
    uint32_t idx1 = (idx0 + cap - 1u) % cap;
    return buf[idx0] + frac * (buf[idx1] - buf[idx0]);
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
    inst->prev_splice_param = inst->params[PARAM_SPLICE];

    inst->wow_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
    inst->flutter_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
    inst->drone_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
    inst->sub_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
    inst->head2_phase = wrap_two_pi(rng_range(inst, 0.0f, MB_TWO_PI));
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

    if (inst->params[PARAM_SPLICE] > 0.08f) {
        mb_trigger_splice(inst, inst->params[PARAM_SPLICE]);
    }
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
    float clamped = clampf(value, g_params[index].min_val, g_params[index].max_val);
    inst->params[index] = clamped;
    if (index == PARAM_SPLICE && clamped > inst->prev_splice_param + 0.08f) {
        mb_trigger_splice(inst, clamped);
    }
    if (index == PARAM_SPLICE) {
        inst->prev_splice_param = clamped;
    }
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

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if (ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) {
            mb_trigger_splice(inst, rng_range(inst, 0.70f, 1.15f));
        } else if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f)) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float freq = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (freq > 440.0f) freq *= 0.5f;
                while (freq < 65.0f) freq *= 2.0f;
                inst->params[PARAM_TONE_HZ] = clampf(freq, 65.0f, 440.0f);
            }
            mb_trigger_splice(inst, 0.65f + 0.35f * clampf((float)ev->data2 / 127.0f, 0.0f, 1.0f));
        }
    }

    uint32_t tape_len = inst->tape_len;
    float max_tap = (float)(tape_len - 32u);
    float smooth_coeff = clampf(MB_TWO_PI * 35.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-MB_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        if ((cv1 > 0.85f || cv2 > 0.85f) && inst->splice_env < 0.20f) {
            mb_trigger_splice(inst, rng_range(inst, 0.70f, 1.10f));
        }

        float tone_hz     = clampf(inst->smooth[PARAM_TONE_HZ]     * powf(2.0f, clampf(cv0 * 0.25f, -0.50f, 0.50f)), 65.0f, 440.0f);
        float wow_norm    = clampf(inst->smooth[PARAM_WOW_FLT]     + cv1 * 0.15f, 0.0f, 1.0f);
        float flutter_spd = clampf(inst->smooth[PARAM_FLUTTER_SPD] + cv1 * 0.12f, 0.0f, 1.0f);
        float sat_norm    = clampf(inst->smooth[PARAM_SAT_DRIVE]   + cv2 * 0.15f, 0.0f, 1.0f);
        float hiss_lp_hz  = clampf(inst->smooth[PARAM_HISS_LP]     + cv0 * 240.0f, 400.0f, 4200.0f);
        float hiss_amt    = clampf(inst->smooth[PARAM_HISS_AMT]    + cv2 * 0.10f, 0.0f, 1.0f);
        int stage         = (int)lroundf(clampf(inst->smooth[PARAM_TAPE_STAGE], 0.0f, 3.0f));
        float splice_amt  = clampf(inst->smooth[PARAM_SPLICE], 0.0f, 1.0f);
        float drift_amt   = clampf(inst->smooth[PARAM_DRIFT], 0.0f, 1.0f);
        float loop_fb_n   = clampf(inst->smooth[PARAM_LOOP_FB]     + cv3 * 0.10f, 0.0f, 1.0f);
        float loop_norm   = clampf(inst->smooth[PARAM_LOOP_SP]     + cv3 * 0.15f, 0.0f, 1.0f);
        float stereo_norm = clampf(inst->smooth[PARAM_STEREO_W]    + cv3 * 0.10f, 0.0f, 1.0f);
        float level_norm  = clampf(inst->smooth[PARAM_LEVEL]       + cv3 * 0.05f, 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        float stage_sub_w = 0.22f;
        float stage_h2_w  = 0.14f;
        float stage_fb_m  = 1.00f;
        float stage_lp_m  = 1.00f;
        switch (stage) {
            case 0: /* 7.5 ips Studio */
                stage_sub_w = 0.16f; stage_h2_w = 0.10f; stage_fb_m = 0.85f; stage_lp_m = 1.20f; break;
            case 1: /* 3.75 ips Warm */
                stage_sub_w = 0.24f; stage_h2_w = 0.15f; stage_fb_m = 1.00f; stage_lp_m = 1.00f; break;
            case 2: /* 1.875 ips Lo-Fi */
                stage_sub_w = 0.28f; stage_h2_w = 0.18f; stage_fb_m = 1.08f; stage_lp_m = 0.78f; break;
            default: /* Endlosschleife / Drift */
                stage_sub_w = 0.22f; stage_h2_w = 0.20f; stage_fb_m = 1.15f; stage_lp_m = 0.88f; break;
        }

        inst->slow_phase    = wrap_two_pi(inst->slow_phase    + MB_TWO_PI * (0.010f + 0.060f * drift_amt + rng_signed(inst) * 0.003f) * inv_sr);
        inst->wow_phase     = wrap_two_pi(inst->wow_phase     + MB_TWO_PI * (0.400f + wow_norm * 2.200f) * inv_sr);
        inst->flutter_phase = wrap_two_pi(inst->flutter_phase + MB_TWO_PI * (4.000f + flutter_spd * 24.000f) * inv_sr);

        float slow_drift = sinf(inst->slow_phase);
        float wow_mod = sinf(inst->wow_phase) * (0.018f * wow_norm);
        float flt_mod = sinf(inst->flutter_phase) * (0.009f * (0.4f + 0.8f * flutter_spd) * wow_norm);
        float pitch_mul = 1.0f + wow_mod + flt_mod + (0.002f + 0.016f * drift_amt) * slow_drift;

        float hz = clampf(tone_hz * pitch_mul, 20.0f, 4000.0f);
        float sub_hz = clampf(hz * 0.5f, 15.0f, 1200.0f);
        float h2_hz = clampf(hz * 1.4983f * (1.0f + (0.001f + 0.010f * drift_amt) * slow_drift), 30.0f, 6000.0f);

        inst->drone_phase = wrap_two_pi(inst->drone_phase + MB_TWO_PI * hz * inv_sr);
        inst->sub_phase   = wrap_two_pi(inst->sub_phase   + MB_TWO_PI * sub_hz * inv_sr);
        inst->head2_phase = wrap_two_pi(inst->head2_phase + MB_TWO_PI * h2_hz * inv_sr);

        if (splice_amt > 0.05f && inst->splice_env < 0.02f && rng01(inst) < (0.00020f * splice_amt)) {
            mb_trigger_splice(inst, splice_amt);
        }
        float splice_decay = expf(-inv_sr / 0.014f);
        inst->splice_env *= splice_decay;
        if (fabsf(inst->splice_env) < 1e-12f) inst->splice_env = 0.0f;

        float drive_gain = 1.0f + sat_norm * 2.1f;
        float multi_voice = sinf(inst->drone_phase) * 0.30f
                          + soft_clip(sinf(inst->sub_phase) * 1.20f, 0.85f) * stage_sub_w
                          + sinf(inst->head2_phase) * stage_h2_w;
        float hiss_sig = rng_signed(inst) * (0.012f + 0.065f * hiss_amt) * (0.4f + 0.6f * sat_norm) * rng_range(inst, 0.75f, 1.25f);
        float tape_sig = soft_clip((multi_voice + hiss_sig) * drive_gain, 0.60f) * 0.34f;
        float splice = rng_signed(inst) * inst->splice_env * (0.06f + 0.26f * splice_amt) * rng_range(inst, 0.7f, 1.2f);

        float az = clampf(inst->splice_az * (0.2f + stereo_norm * 0.95f), -1.0f, 1.0f);
        float theta = az * MB_HALF_PI;
        float itd_sec = (MB_HEAD_RADIUS_M / MB_SOUND_SPEED_MPS) * (theta + sinf(theta));
        float itd_samples = itd_sec * (float)sr;

        float pan_pos = 0.5f * (1.0f + az);
        float ild_l = cosf(pan_pos * MB_HALF_PI);
        float ild_r = sinf(pan_pos * MB_HALF_PI);
        float elev = 1.0f + inst->splice_el * 0.12f * stereo_norm;

        float d_itd_l = (itd_samples > 0.0f)
            ? tap_read_linear(inst->tape_l, tape_len, inst->tape_idx, itd_samples) * 0.15f
            : 0.0f;
        float d_itd_r = (itd_samples < 0.0f)
            ? tap_read_linear(inst->tape_r, tape_len, inst->tape_idx, -itd_samples) * 0.15f
            : 0.0f;

        float spread = 0.2f + 0.45f * stereo_norm;
        float s_l = (tape_sig * (0.5f - spread * 0.35f) + splice * ild_l * (0.5f + spread * 0.5f) + d_itd_l) * elev;
        float s_r = (tape_sig * (0.5f + spread * 0.35f) + splice * ild_r * (0.5f + spread * 0.5f) + d_itd_r) * (2.0f - elev);

        float tap_l = clampf((float)sr * (0.055f + 0.18f * loop_norm) * (1.0f + 0.015f * wow_mod * 60.0f), 24.0f, max_tap);
        float tap_r = clampf((float)sr * (0.088f + 0.24f * loop_norm) * (1.0f - 0.015f * wow_mod * 60.0f), 24.0f, max_tap);
        float fb = clampf((0.10f + 0.18f * loop_norm + 0.28f * loop_fb_n) * stage_fb_m, 0.0f, 0.58f);
        float wet = clampf(0.14f + 0.38f * loop_norm, 0.0f, 0.54f);
        float dry = 1.0f - 0.25f * wet;

        float d_l = tap_read_linear(inst->tape_l, tape_len, inst->tape_idx, tap_l);
        float d_r = tap_read_linear(inst->tape_r, tape_len, inst->tape_idx, tap_r);

        inst->tape_l[inst->tape_idx] = soft_clip(s_l * 0.44f + d_r * fb * 0.8f + d_l * fb * 0.2f, 0.62f);
        inst->tape_r[inst->tape_idx] = soft_clip(s_r * 0.44f + d_l * fb * 0.8f + d_r * fb * 0.2f, 0.62f);
        inst->tape_idx = (inst->tape_idx + 1u) % tape_len;

        float eff_lp = clampf(hiss_lp_hz * stage_lp_m * (0.85f + 0.3f * slow_drift), 180.0f, 6500.0f);
        float lp_alpha = clampf(MB_TWO_PI * eff_lp * inv_sr, 0.02f, 0.80f);
        inst->lp_l += lp_alpha * ((s_l * dry + d_l * wet) - inst->lp_l);
        inst->lp_r += lp_alpha * ((s_r * dry + d_r * wet) - inst->lp_r);

        float dc_l = inst->lp_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = inst->lp_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = inst->lp_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = inst->lp_r;
        inst->dc_y_r = dc_r_val;

        float out_gain = (level_norm <= 0.005f) ? 0.0f : clampf(powf(level_norm, 0.82f) * 0.90f, 0.0f, 0.95f);
        out_l[i] = soft_clip(dc_l * out_gain, 0.65f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.65f);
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
