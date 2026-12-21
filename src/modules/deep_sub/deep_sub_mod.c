#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DS_TWO_PI       6.28318530717958647692f
#define DS_DEFAULT_SEED 1337ULL

typedef enum ds_param_idx {
    PARAM_NOTE = 0,
    PARAM_DECAY,
    PARAM_WARMTH,
    PARAM_CUTOFF,
    PARAM_GLIDE,
    PARAM_DRIVE,
    PARAM_SUB_BOOST,
    PARAM_SUB_OCT,
    PARAM_PULSE_RATE,
    PARAM_STEREO_DETUNE,
    PARAM_LEVEL,
    PARAM_COUNT
} ds_param_idx_t;

typedef struct ds_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float pitch_cv;
    float velocity;
    int gate_high;
    int last_trig_high;

    double phase_l;
    double phase_r;
    double sub_phase;
    double oct_phase;
    float current_hz;

    float env;
    float pulse_ph;
    float drift_ph;

    float lp1_l;
    float lp2_l;
    float lp1_r;
    float lp2_r;
    float sub_lp;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} ds_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "note",          "Note",          "midi", "core",    0.0f, 127.0f, 33.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  1u, "decay",         "Decay",         "",     "env",     0.0f,   1.0f,  0.70f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "warmth",        "Warmth",        "",     "timbre",  0.0f,   1.0f,  0.34f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "cutoff",        "Cutoff",        "",     "filter",  0.0f,   1.0f,  0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "glide",         "Glide",         "",     "pitch",   0.0f,   1.0f,  0.18f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "drive",         "Drive",         "",     "sat",     0.0f,   1.0f,  0.28f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "sub_boost",     "Sub Boost",     "",     "sub",     0.0f,   1.0f,  0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "sub_oct",       "Sub Oct",       "",     "sub",     0.0f,   1.0f,  0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "pulse_rate",    "Pulse Rate",    "",     "motion",  0.0f,   1.0f,  0.30f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "stereo_detune", "Stereo Detune", "",     "space",   0.0f,   1.0f,  0.22f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "level",         "Level",         "",     "out",     0.0f,   1.5f,  0.85f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, DS_TWO_PI);
    if (x < 0.0f) x += DS_TWO_PI;
    return x;
}

static inline double wrap_unit_d(double p) {
    if (!isfinite(p)) return 0.0;
    double x = fmod(p, 1.0);
    if (x < 0.0) x += 1.0;
    return x;
}

static inline float midi_to_hz(float note) {
    float n = clampf(note, 0.0f, 127.0f);
    return 440.0f * powf(2.0f, (n - 69.0f) / 12.0f);
}

static inline float tri_from_phase(double p) {
    double shifted = p - 0.25 - floor(p - 0.25 + 0.5);
    return (float)(1.0 - 4.0 * fabs(shifted));
}

static inline float soft_sat(float x, float drive) {
    if (!isfinite(x)) return 0.0f;
    float d = clampf(drive, 0.0f, 1.0f);
    float g = 1.0f + d * 3.2f;
    float y = tanhf(x * g);
    float norm = tanhf(g);
    return (norm > 1e-4f) ? (y / norm) : y;
}

static inline float soft_limit(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float ceiling = (lim > 0.05f) ? lim : 0.05f;
    float a = fabsf(x);
    float k = ceiling * 0.74f;
    if (a <= k) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = a - k;
    float span = ceiling - k;
    return sign * (k + span * (over / (over + span * 1.05f)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(ds_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static void ds_trigger_on(ds_inst_t* inst, float vel) {
    inst->velocity = clampf(vel, 0.10f, 1.0f);
    inst->gate_high = 1;
    inst->env = 1.0f;
}

static void ds_trigger_off(ds_inst_t* inst) {
    inst->gate_high = 0;
}

static void ds_reset_state(ds_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : DS_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->pitch_cv = 0.0f;
    inst->velocity = 0.85f;
    inst->gate_high = 0;
    inst->last_trig_high = 0;

    inst->phase_l = wrap_unit_d(rng01(inst) * 0.25);
    inst->phase_r = wrap_unit_d(inst->phase_l + 0.03);
    inst->sub_phase = 0.0;
    inst->oct_phase = 0.0;
    inst->current_hz = midi_to_hz(inst->params[PARAM_NOTE]);

    inst->env = 0.72f;
    inst->pulse_ph = 0.0f;
    inst->drift_ph = wrap_two_pi(rng01(inst) * DS_TWO_PI);

    inst->lp1_l = 0.0f;
    inst->lp2_l = 0.0f;
    inst->lp1_r = 0.0f;
    inst->lp2_r = 0.0f;
    inst->sub_lp = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
}

static void ds_handle_events(ds_inst_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!ctx || !ctx->events || ctx->num_events == 0u) return;
    for (uint32_t i = 0u; i < ctx->num_events; ++i) {
        const synaps_dsp_event_t* ev = &ctx->events[i];
        switch (ev->type) {
            case SYNAPS_DSP_EVENT_NOTE_ON:
                if (ev->data2 > 0) {
                    inst->params[PARAM_NOTE] = clampf((float)ev->data1, 0.0f, 127.0f);
                    ds_trigger_on(inst, (float)ev->data2 / 127.0f);
                } else {
                    ds_trigger_off(inst);
                }
                break;
            case SYNAPS_DSP_EVENT_NOTE_OFF:
                ds_trigger_off(inst);
                break;
            case SYNAPS_DSP_EVENT_GATE: {
                int high = (ev->value > 0.5f) || (ev->data2 > 0);
                if (high) {
                    ds_trigger_on(inst, (ev->value > 0.0f) ? ev->value : 0.85f);
                } else {
                    ds_trigger_off(inst);
                }
                break;
            }
            case SYNAPS_DSP_EVENT_PITCH_CV:
                if (isfinite(ev->value)) {
                    inst->pitch_cv = clampf(ev->value, -48.0f, 48.0f);
                }
                break;
            case SYNAPS_DSP_EVENT_CC:
                if (ev->data1 >= 0 && (uint32_t)ev->data1 < PARAM_COUNT) {
                    uint32_t p = (uint32_t)ev->data1;
                    inst->params[p] = clampf(ev->value, g_params[p].min_val, g_params[p].max_val);
                }
                break;
            default:
                break;
        }
    }
}

static synaps_dsp_status_t ds_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ds_inst_t* inst = (ds_inst_t*)calloc(1u, sizeof(ds_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    ds_reset_state(inst, DS_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void ds_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t ds_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ds_reset_state((ds_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ds_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ds_inst_t* inst = (ds_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    ds_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void ds_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const ds_inst_t* inst = (const ds_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 4096u;
}

static uint32_t ds_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t ds_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ds_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    ds_inst_t* inst = (ds_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float ds_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const ds_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t ds_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || ctx->num_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ds_inst_t* inst = (ds_inst_t*)instance;
    ds_handle_events(inst, ctx);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float smooth_coeff = clampf(DS_TWO_PI * 24.0f * inv_sr, 0.001f, 0.20f);
    float dc_r = expf(-DS_TWO_PI * 40.0f * inv_sr);

    for (uint32_t i = 0u; i < ctx->num_frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        int trig_high = (fabsf(cv1) > 0.85f || fabsf(cv2) > 0.85f) ? 1 : 0;
        if (trig_high && !inst->last_trig_high) {
            ds_trigger_on(inst, 0.90f);
        }
        inst->last_trig_high = trig_high;

        float note          = clampf(inst->smooth[PARAM_NOTE] + inst->pitch_cv + cv0 * 12.0f, 16.0f, 84.0f);
        float decay_norm    = clampf(inst->smooth[PARAM_DECAY] + cv3 * 0.25f, 0.0f, 1.0f);
        float warmth        = clampf(inst->smooth[PARAM_WARMTH] + cv1 * 0.25f, 0.0f, 1.0f);
        float cutoff_norm   = clampf(inst->smooth[PARAM_CUTOFF] + cv2 * 0.25f, 0.0f, 1.0f);
        float glide_norm    = clampf(inst->smooth[PARAM_GLIDE], 0.0f, 1.0f);
        float drive         = clampf(inst->smooth[PARAM_DRIVE], 0.0f, 1.0f);
        float sub_boost     = clampf(inst->smooth[PARAM_SUB_BOOST], 0.0f, 1.0f);
        float sub_oct       = clampf(inst->smooth[PARAM_SUB_OCT], 0.0f, 1.0f);
        float pulse_rate    = clampf(inst->smooth[PARAM_PULSE_RATE], 0.0f, 1.0f);
        float stereo_detune = clampf(inst->smooth[PARAM_STEREO_DETUNE], 0.0f, 1.0f);
        float level         = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.5f);

        if (level <= 0.005f) {
            out_l[i] = 0.0f;
            if (out_r) out_r[i] = 0.0f;
            continue;
        }

        float target_hz = clampf(midi_to_hz(note), 24.0f, 880.0f);
        float glide_s = 0.003f + powf(glide_norm, 2.0f) * 0.28f;
        float glide_coeff = expf(-1.0f / (glide_s * (float)sr));
        inst->current_hz = target_hz + (inst->current_hz - target_hz) * glide_coeff;

        inst->drift_ph = wrap_two_pi(inst->drift_ph + DS_TWO_PI * (0.04f + 0.14f * stereo_detune) * inv_sr);
        float drift_s = sinf(inst->drift_ph);

        float det_cents = stereo_detune * (2.5f + 4.0f * warmth);
        float ratio_l = powf(2.0f, -det_cents / 1200.0f);
        float ratio_r = powf(2.0f,  det_cents / 1200.0f);

        float hz_l = clampf(inst->current_hz * ratio_l * (1.0f + 0.0015f * drift_s * stereo_detune), 24.0f, 960.0f);
        float hz_r = clampf(inst->current_hz * ratio_r * (1.0f - 0.0015f * drift_s * stereo_detune), 24.0f, 960.0f);
        float sub_hz = clampf(inst->current_hz * 0.5f, 22.0f, 440.0f);
        float oct_hz = clampf(inst->current_hz * 0.25f, 20.0f, 220.0f);

        inst->phase_l = wrap_unit_d(inst->phase_l + (double)hz_l / sr);
        inst->phase_r = wrap_unit_d(inst->phase_r + (double)hz_r / sr);
        inst->sub_phase = wrap_unit_d(inst->sub_phase + (double)sub_hz / sr);
        inst->oct_phase = wrap_unit_d(inst->oct_phase + (double)oct_hz / sr);

        float sine_l = sinf((float)(inst->phase_l * DS_TWO_PI));
        float sine_r = sinf((float)(inst->phase_r * DS_TWO_PI));
        float tri_l  = tri_from_phase(inst->phase_l);
        float tri_r  = tri_from_phase(inst->phase_r);

        float sub_sine = sinf((float)(inst->sub_phase * DS_TWO_PI));
        float oct_sine = sinf((float)(inst->oct_phase * DS_TWO_PI));

        float sub_raw = sub_sine * (0.65f + 0.55f * sub_boost) + oct_sine * (0.15f + 0.65f * sub_oct);
        float sub_alpha = clampf(DS_TWO_PI * 110.0f * inv_sr, 0.002f, 0.25f);
        inst->sub_lp += sub_alpha * (sub_raw - inst->sub_lp);

        float harm_l = sinf((float)(inst->phase_l * DS_TWO_PI * 2.0)) * 0.22f + sinf((float)(inst->phase_l * DS_TWO_PI * 3.0)) * 0.09f;
        float harm_r = sinf((float)(inst->phase_r * DS_TWO_PI * 2.0)) * 0.22f + sinf((float)(inst->phase_r * DS_TWO_PI * 3.0)) * 0.09f;

        float osc_l = (sine_l * (1.0f - warmth * 0.45f) + tri_l * (warmth * 0.55f) + harm_l * warmth) * 0.72f + inst->sub_lp * (0.45f + 0.55f * sub_boost);
        float osc_r = (sine_r * (1.0f - warmth * 0.45f) + tri_r * (warmth * 0.55f) + harm_r * warmth) * 0.72f + inst->sub_lp * (0.45f + 0.55f * sub_boost);

        float cut_hz = clampf(55.0f * powf(2.0f, cutoff_norm * 5.2f) + warmth * 140.0f, 45.0f, 4200.0f);
        float lp_alpha = clampf(1.0f - expf(-DS_TWO_PI * cut_hz * inv_sr), 0.002f, 0.85f);

        inst->lp1_l += lp_alpha * (osc_l - inst->lp1_l);
        inst->lp2_l += lp_alpha * (inst->lp1_l - inst->lp2_l);
        inst->lp1_r += lp_alpha * (osc_r - inst->lp1_r);
        inst->lp2_r += lp_alpha * (inst->lp1_r - inst->lp2_r);

        float pulse_hz = 0.25f + pulse_rate * 4.5f;
        inst->pulse_ph = wrap_two_pi(inst->pulse_ph + DS_TWO_PI * pulse_hz * inv_sr);
        float pulse_mod = 1.0f - (0.08f + 0.24f * pulse_rate) * (0.5f - 0.5f * cosf(inst->pulse_ph));

        float env_floor = inst->gate_high ? 0.55f : 0.62f;
        float env_eff = env_floor + (1.0f - env_floor) * inst->env;
        float shaped_l = soft_sat(inst->lp2_l * env_eff * pulse_mod, drive) + inst->sub_lp * 0.25f;
        float shaped_r = soft_sat(inst->lp2_r * env_eff * pulse_mod, drive) + inst->sub_lp * 0.25f;

        float rel_s = inst->gate_high
            ? (0.25f + powf(decay_norm, 2.0f) * 2.40f)
            : (0.12f + powf(decay_norm, 1.8f) * 1.40f);
        float env_coeff = expf(-1.0f / (rel_s * (float)sr));
        inst->env = 0.25f + (inst->env - 0.25f) * env_coeff;

        float dc_l = shaped_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = shaped_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = shaped_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = shaped_r;
        inst->dc_y_r = dc_r_val;

        float norm_lvl = clampf(level / 1.5f, 0.0f, 1.0f);
        float out_gain = (norm_lvl <= 0.01f) ? 0.0f : (powf(norm_lvl, 0.72f) * inst->velocity * 1.95f);

        float final_l = soft_limit(dc_l * out_gain, 0.88f);
        float final_r = soft_limit(dc_r_val * out_gain, 0.88f);
        out_l[i] = final_l;
        if (out_r) {
            out_r[i] = final_r;
        }
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_ds_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ds_create,
    ds_destroy,
    ds_reset,
    ds_set_sample_rate,
    ds_get_io_spec,
    ds_get_param_count,
    ds_get_param_info,
    ds_set_param,
    ds_get_param,
    ds_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_ds_api;
}
