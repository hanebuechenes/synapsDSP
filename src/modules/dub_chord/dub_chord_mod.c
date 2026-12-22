#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DC_TWO_PI (6.28318530717958647692f)
#define DC_HALF_PI (1.57079632679489661923f)
#define DC_VOICES 4u
#define DC_MAX_DLY_SEC 1.50f
#define DC_DEFAULT_SEED 1337ULL

typedef enum dc_param_idx {
    PARAM_ROOT_HZ = 0,
    PARAM_CHORD_MODE = 1,
    PARAM_DETUNE = 2,
    PARAM_CUTOFF_HZ = 3,
    PARAM_RESO = 4,
    PARAM_ENV_AMT = 5,
    PARAM_DECAY_MS = 6,
    PARAM_DRIVE = 7,
    PARAM_ECHO_FB = 8,
    PARAM_ECHO_TIME = 9,
    PARAM_STEREO_W = 10,
    PARAM_LEVEL = 11,
    PARAM_COUNT = 12
} dc_param_idx_t;

typedef struct dc_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float phase[DC_VOICES];
    float sub_phase;
    float lfo_phase;

    float env_val;
    float env_phase;
    float declick_env;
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
} dc_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "root_hz",    "Root Hz",    "Hz", "Chord",  45.0f,  260.0f,  82.0f,   1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "chord_mode", "Chord Mode", "",   "Chord",  0.0f,   3.0f,    1.0f,    1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    {  2u, "detune",     "Detune",     "",   "Chord",  0.0f,   1.0f,    0.32f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "cutoff_hz",  "Cutoff Hz",  "Hz", "Filter", 140.0f, 6400.0f, 1450.0f, 10.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  4u, "reso",       "Reso",       "",   "Filter", 0.0f,   0.92f,   0.38f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "env_amt",    "Env Amt",    "",   "Stab",   0.0f,   1.0f,    0.65f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "decay_ms",   "Decay ms",   "ms", "Stab",   45.0f,  1200.0f, 260.0f,  5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  7u, "drive",      "Drive",      "",   "Stab",   0.0f,   1.0f,    0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "echo_fb",    "Echo FB",    "",   "Echo",   0.0f,   0.85f,   0.46f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "echo_time",  "Echo Time",  "",   "Echo",   0.0f,   1.0f,    0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "stereo_w",   "Stereo W",   "",   "Space",  0.0f,   1.0f,    0.76f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.74f,   0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, DC_TWO_PI);
    if (x < 0.0f) x += DC_TWO_PI;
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

static inline float rng01(dc_inst_t* inst) {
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

static void dc_trigger_stab(dc_inst_t* inst, float vel) {
    float target = clampf(0.65f + 0.35f * vel, 0.35f, 1.0f);
    inst->env_val = 0.5f * inst->env_val + 0.5f * target;
    inst->env_phase = 0.0f;
    inst->declick_env = 0.02f;
    inst->lp_l *= 0.5f;
    inst->lp_r *= 0.5f;
    inst->bp_l *= 0.5f;
    inst->bp_r *= 0.5f;
}

static synaps_dsp_status_t dc_realloc_dly(dc_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)DC_MAX_DLY_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* dl = (float*)calloc((size_t)cap, sizeof(float));
    float* dr = (float*)calloc((size_t)cap, sizeof(float));
    if (!dl || !dr) {
        free(dl); free(dr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(inst->dly_l); free(inst->dly_r);
    inst->dly_l = dl; inst->dly_r = dr;
    inst->dly_cap = cap;
    inst->dly_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void dc_reset_state(dc_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : DC_DEFAULT_SEED;
    inst->rng_state = inst->seed;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }
    for (uint32_t v = 0u; v < DC_VOICES; ++v) {
        inst->phase[v] = wrap_two_pi(rng01(inst) * DC_TWO_PI);
    }
    inst->sub_phase = wrap_two_pi(rng01(inst) * DC_TWO_PI);
    inst->lfo_phase = wrap_two_pi(rng01(inst) * DC_TWO_PI);
    inst->env_val = 0.0f;
    inst->env_phase = 0.0f;
    inst->declick_env = 1.0f;
    inst->lp_l = inst->lp_r = 0.0f;
    inst->bp_l = inst->bp_r = 0.0f;
    inst->dc_x_l = inst->dc_x_r = 0.0f;
    inst->dc_y_l = inst->dc_y_r = 0.0f;
    inst->dly_idx = 0u;
    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, (size_t)inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, (size_t)inst->dly_cap * sizeof(float));
}

static synaps_dsp_status_t dc_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dc_inst_t* inst = (dc_inst_t*)calloc(1, sizeof(dc_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (dc_realloc_dly(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    dc_reset_state(inst, DC_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void dc_destroy(synaps_dsp_instance_t* instance) {
    dc_inst_t* inst = (dc_inst_t*)instance;
    if (!inst) return;
    free(inst->dly_l);
    free(inst->dly_r);
    free(inst);
}

static synaps_dsp_status_t dc_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    dc_reset_state((dc_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dc_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dc_inst_t* inst = (dc_inst_t*)instance;
    if (dc_realloc_dly(inst, sample_rate) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    dc_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void dc_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const dc_inst_t* inst = (const dc_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t dc_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t dc_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dc_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dc_inst_t* inst = (dc_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float dc_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const dc_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t dc_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dc_inst_t* inst = (dc_inst_t*)instance;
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
            dc_trigger_stab(inst, 0.85f);
        } else if (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f)) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float freq = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (freq > 260.0f) freq *= 0.5f;
                while (freq < 45.0f) freq *= 2.0f;
                inst->params[PARAM_ROOT_HZ] = clampf(freq, 45.0f, 260.0f);
            }
            dc_trigger_stab(inst, clampf((float)ev->data2 / 127.0f, 0.25f, 1.0f));
        }
    }

    static const float chord_table[4][4] = {
        { 1.00000f, 1.18921f, 1.49831f, 1.78180f }, /* m7 */
        { 1.00000f, 1.18921f, 1.49831f, 2.00000f }, /* m7 octave */
        { 1.00000f, 1.12246f, 1.49831f, 1.78180f }, /* m9 dub */
        { 1.00000f, 1.33484f, 1.49831f, 1.88775f }  /* sus4/maj7 */
    };

    float smooth_c = clampf(DC_TWO_PI * 30.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-DC_TWO_PI * 20.0f * inv_sr);
    uint32_t cap = inst->dly_cap;

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_c;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float root_hz   = clampf(inst->smooth[PARAM_ROOT_HZ] * powf(2.0f, cv0 * 0.25f), 45.0f, 260.0f);
        int cmode       = (int)lroundf(clampf(inst->smooth[PARAM_CHORD_MODE], 0.0f, 3.0f));
        float detune    = clampf(inst->smooth[PARAM_DETUNE] + cv1 * 0.15f, 0.0f, 1.0f);
        float cut_base  = clampf(inst->smooth[PARAM_CUTOFF_HZ] * powf(2.0f, cv2 * 0.60f), 140.0f, 6400.0f);
        float reso      = clampf(inst->smooth[PARAM_RESO], 0.0f, 0.92f);
        float env_amt   = clampf(inst->smooth[PARAM_ENV_AMT] + cv2 * 0.15f, 0.0f, 1.0f);
        float decay_sec = clampf(inst->smooth[PARAM_DECAY_MS] * 0.001f, 0.045f, 1.20f);
        float drive     = clampf(inst->smooth[PARAM_DRIVE], 0.0f, 1.0f);
        float echo_fb   = clampf(inst->smooth[PARAM_ECHO_FB] + cv3 * 0.10f, 0.0f, 0.80f);
        float echo_t    = clampf(inst->smooth[PARAM_ECHO_TIME] + cv3 * 0.15f, 0.0f, 1.0f);
        float width     = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level     = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        /* Rhythmisches Dub-Stab-Gate falls kein externes Event anliegt */
        inst->env_phase += inv_sr / (0.35f + 0.65f * decay_sec);
        if (inst->env_phase >= 1.0f) {
            inst->env_phase -= 1.0f;
            if (inst->env_val < 0.12f) {
                dc_trigger_stab(inst, 0.72f + 0.25f * rng01(inst));
            }
        }
        float dec_coeff = expf(-inv_sr / decay_sec);
        inst->env_val *= dec_coeff;
        if (inst->env_val < 1e-6f) inst->env_val = 0.0f;

        inst->lfo_phase = wrap_two_pi(inst->lfo_phase + DC_TWO_PI * (0.08f + 0.45f * detune) * inv_sr);
        float lfo = sinf(inst->lfo_phase);

        inst->sub_phase = wrap_two_pi(inst->sub_phase + DC_TWO_PI * (root_hz * 0.5f) * inv_sr);
        float sub_sig = sinf(inst->sub_phase) * 0.18f;

        float chord_l = sub_sig;
        float chord_r = sub_sig * 0.92f;
        for (uint32_t v = 0u; v < DC_VOICES; ++v) {
            float spread_cents = ((float)v - 1.5f) * (2.0f + 16.0f * detune) + lfo * (1.5f + 6.0f * detune) * (float)(v + 1u);
            float f_v = clampf(root_hz * chord_table[cmode][v] * powf(2.0f, spread_cents / 1200.0f), 25.0f, 6000.0f);
            inst->phase[v] = wrap_two_pi(inst->phase[v] + DC_TWO_PI * f_v * inv_sr);

            float saw_approx = sinf(inst->phase[v]) + 0.45f * sinf(inst->phase[v] * 2.0f) + 0.22f * sinf(inst->phase[v] * 3.0f);
            float pan = (float)v / (float)(DC_VOICES - 1u);
            chord_l += saw_approx * (0.14f * (1.0f - 0.35f * width * pan));
            chord_r += saw_approx * (0.14f * (1.0f - 0.35f * width * (1.0f - pan)));
        }

        float dc_c = 1.0f - expf(-DC_TWO_PI * 160.0f * inv_sr);
        inst->declick_env += (1.0f - inst->declick_env) * dc_c;
        float dc_s = inst->declick_env * inst->declick_env;
        float stab_gain = (0.22f + 0.78f * inst->env_val) * (0.35f + 0.65f * dc_s);
        float pre_l = soft_clip(chord_l * stab_gain * (1.0f + drive * 2.2f), 0.78f);
        float pre_r = soft_clip(chord_r * stab_gain * (1.0f + drive * 2.2f), 0.78f);

        float eff_cut = clampf(cut_base * (1.0f + env_amt * inst->env_val * 2.8f + lfo * 0.12f), 110.0f, 9000.0f);
        float f_a = clampf(DC_TWO_PI * eff_cut * inv_sr, 0.004f, 0.72f);
        float fb_k = reso * 0.85f;

        inst->lp_l += f_a * ((pre_l - fb_k * inst->bp_l) - inst->lp_l);
        inst->bp_l += f_a * (inst->lp_l - inst->bp_l);
        inst->lp_r += f_a * ((pre_r - fb_k * inst->bp_r) - inst->lp_r);
        inst->bp_r += f_a * (inst->lp_r - inst->bp_r);

        float filt_l = soft_clip(inst->lp_l + reso * 0.25f * inst->bp_l, 0.75f);
        float filt_r = soft_clip(inst->lp_r + reso * 0.25f * inst->bp_r, 0.75f);

        float d_l = clampf((float)sr * (0.09f + 0.42f * echo_t), 48.0f, (float)(cap - 16u));
        float d_r = clampf((float)sr * (0.14f + 0.56f * echo_t), 48.0f, (float)(cap - 16u));
        float ech_l = dly_read(inst->dly_l, cap, inst->dly_idx, d_l);
        float ech_r = dly_read(inst->dly_r, cap, inst->dly_idx, d_r);

        float fb = clampf(echo_fb * 0.72f, 0.0f, 0.68f);
        inst->dly_l[inst->dly_idx] = soft_clip(filt_l * 0.55f + ech_r * fb, 0.82f);
        inst->dly_r[inst->dly_idx] = soft_clip(filt_r * 0.55f + ech_l * fb, 0.82f);
        inst->dly_idx = (inst->dly_idx + 1u) % cap;

        float mix_l = filt_l * 0.72f + ech_l * 0.42f;
        float mix_r = filt_r * 0.72f + ech_r * 0.42f;

        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * (0.30f + 1.35f * width);
        mix_l = mid + side;
        mix_r = mid - side;

        float dcl = mix_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = mix_l; inst->dc_y_l = dcl;
        float dcr = mix_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = mix_r; inst->dc_y_r = dcr;

        float gain = (level <= 0.005f) ? 0.0f : clampf(powf(level, 0.75f) * 1.58f, 0.0f, 1.85f);
        float yl = soft_clip(dcl * gain * 0.90f, 0.74f);
        float yr = soft_clip(dcr * gain * 0.90f, 0.74f);
        float max_step = 0.28f;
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

static const synaps_dsp_api_t g_dc_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    dc_create,
    dc_destroy,
    dc_reset,
    dc_set_sample_rate,
    dc_get_io_spec,
    dc_get_param_count,
    dc_get_param_info,
    dc_set_param,
    dc_get_param,
    dc_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_dc_api;
}
