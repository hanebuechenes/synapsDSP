#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DK_TWO_PI       6.28318530717958647692f
#define DK_DEFAULT_SEED 1337ULL

typedef enum dk_param_idx {
    PARAM_NOTE = 0,
    PARAM_DECAY,
    PARAM_PITCH_ENV,
    PARAM_PITCH_DECAY,
    PARAM_PUNCH,
    PARAM_SUB_WEIGHT,
    PARAM_TONE,
    PARAM_DRIVE,
    PARAM_CLICK,
    PARAM_LEVEL,
    PARAM_COUNT
} dk_param_idx_t;

typedef struct dk_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float pitch_cv;
    float velocity;
    int gate_high;
    int external_events_seen;
    int last_trig_high;

    double step_phase;
    double osc_phase;
    double sub_phase;

    float amp_env;
    float pitch_env;
    float punch_env;
    float click_env;

    float click_lp;
    float click_hp;
    float body_lp1;
    float body_lp2;
    float sub_lp;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} dk_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "note",        "Note",        "midi", "core",    0.0f, 127.0f, 33.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "decay",       "Decay",       "",     "env",     0.0f,   1.0f, 0.56f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "pitch_env",   "Pitch Env",   "",     "pitch",   0.0f,   1.0f, 0.62f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "pitch_decay", "Pitch Decay", "",     "pitch",   0.0f,   1.0f, 0.32f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "punch",       "Punch",       "",     "body",    0.0f,   1.0f, 0.58f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "sub_weight",  "Sub Weight",  "",     "sub",     0.0f,   1.0f, 0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "tone",        "Tone",        "",     "timbre",  0.0f,   1.0f, 0.42f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "drive",       "Drive",       "",     "sat",     0.0f,   1.0f, 0.36f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "click",       "Click",       "",     "trans",   0.0f,   1.0f, 0.28f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",       "Level",       "",     "out",     0.0f,   1.5f, 0.85f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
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

static inline float soft_sat(float x, float drive) {
    if (!isfinite(x)) return 0.0f;
    float d = clampf(drive, 0.0f, 1.0f);
    float g = 1.0f + d * 3.8f;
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

static inline float rng_unit(dk_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return ((float)((r >> 40) & 0x00ffffffULL) / 8388608.0f) - 1.0f;
}

static void dk_retrigger(dk_inst_t* inst, float vel) {
    inst->velocity = clampf(vel, 0.15f, 1.0f);
    inst->amp_env = 1.0f;
    inst->pitch_env = 1.0f;
    inst->punch_env = 1.0f;
    inst->click_env = 1.0f;
    inst->osc_phase = 0.0;
    inst->sub_phase = 0.0;
}

static void dk_reset_state(dk_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : DK_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->pitch_cv = 0.0f;
    inst->velocity = 0.90f;
    inst->gate_high = 0;
    inst->external_events_seen = 0;
    inst->last_trig_high = 0;

    inst->step_phase = 0.0;
    inst->osc_phase = 0.0;
    inst->sub_phase = 0.0;

    inst->amp_env = 0.0f;
    inst->pitch_env = 0.0f;
    inst->punch_env = 0.0f;
    inst->click_env = 0.0f;

    inst->click_lp = 0.0f;
    inst->click_hp = 0.0f;
    inst->body_lp1 = 0.0f;
    inst->body_lp2 = 0.0f;
    inst->sub_lp = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    dk_retrigger(inst, 0.90f);
}

static void dk_handle_events(dk_inst_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!ctx || !ctx->events || ctx->num_events == 0u) return;
    inst->external_events_seen = 1;
    for (uint32_t i = 0u; i < ctx->num_events; ++i) {
        const synaps_dsp_event_t* ev = &ctx->events[i];
        switch (ev->type) {
            case SYNAPS_DSP_EVENT_NOTE_ON:
                if (ev->data2 > 0) {
                    inst->params[PARAM_NOTE] = clampf((float)ev->data1, 0.0f, 127.0f);
                    inst->gate_high = 1;
                    dk_retrigger(inst, (float)ev->data2 / 127.0f);
                } else {
                    inst->gate_high = 0;
                }
                break;
            case SYNAPS_DSP_EVENT_NOTE_OFF:
                inst->gate_high = 0;
                break;
            case SYNAPS_DSP_EVENT_GATE: {
                int high = (ev->value > 0.5f) || (ev->data2 > 0);
                if (high && !inst->gate_high) {
                    dk_retrigger(inst, (ev->value > 0.0f) ? ev->value : 0.90f);
                }
                inst->gate_high = high;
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

static synaps_dsp_status_t dk_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dk_inst_t* inst = (dk_inst_t*)calloc(1u, sizeof(dk_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    dk_reset_state(inst, DK_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void dk_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t dk_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    dk_reset_state((dk_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dk_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dk_inst_t* inst = (dk_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    dk_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void dk_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const dk_inst_t* inst = (const dk_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 4096u;
}

static uint32_t dk_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t dk_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dk_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    dk_inst_t* inst = (dk_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float dk_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const dk_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t dk_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || ctx->num_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dk_inst_t* inst = (dk_inst_t*)instance;
    dk_handle_events(inst, ctx);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float smooth_coeff = clampf(DK_TWO_PI * 28.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-DK_TWO_PI * 10.0f * inv_sr);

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
            dk_retrigger(inst, 0.95f);
        }
        inst->last_trig_high = trig_high;

        float note        = clampf(inst->smooth[PARAM_NOTE] + inst->pitch_cv + cv0 * 12.0f, 18.0f, 84.0f);
        float decay_norm  = clampf(inst->smooth[PARAM_DECAY] + cv1 * 0.25f, 0.0f, 1.0f);
        float p_env_amt   = clampf(inst->smooth[PARAM_PITCH_ENV] + cv2 * 0.25f, 0.0f, 1.0f);
        float p_dec_norm  = clampf(inst->smooth[PARAM_PITCH_DECAY], 0.0f, 1.0f);
        float punch       = clampf(inst->smooth[PARAM_PUNCH], 0.0f, 1.0f);
        float sub_weight  = clampf(inst->smooth[PARAM_SUB_WEIGHT], 0.0f, 1.0f);
        float tone_norm   = clampf(inst->smooth[PARAM_TONE] + cv3 * 0.25f, 0.0f, 1.0f);
        float drive       = clampf(inst->smooth[PARAM_DRIVE], 0.0f, 1.0f);
        float click_amt   = clampf(inst->smooth[PARAM_CLICK], 0.0f, 1.0f);
        float level       = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.5f);

        if (level <= 0.005f) {
            out_l[i] = 0.0f;
            if (out_r) out_r[i] = 0.0f;
            continue;
        }

        /* Im Test-/Standalone-Modus ohne externe Events: sauberer Deep-Techno-Groove (~126 BPM, 4/4) */
        if (!inst->external_events_seen) {
            double groove_hz = 2.10;
            inst->step_phase += groove_hz / sr;
            if (inst->step_phase >= 1.0) {
                inst->step_phase -= floor(inst->step_phase);
                dk_retrigger(inst, 0.92f);
            }
        }

        float base_hz = clampf(midi_to_hz(note), 28.0f, 440.0f);

        float amp_tau_s   = 0.09f + powf(decay_norm, 1.85f) * 1.15f;
        float pitch_tau_s = 0.008f + powf(p_dec_norm, 1.65f) * 0.14f;
        float punch_tau_s = 0.004f + powf(p_dec_norm, 1.4f) * 0.045f;
        float click_tau_s = 0.0012f + tone_norm * 0.0075f;

        float amp_coeff   = expf(-1.0f / (amp_tau_s * (float)sr));
        float pitch_coeff = expf(-1.0f / (pitch_tau_s * (float)sr));
        float punch_coeff = expf(-1.0f / (punch_tau_s * (float)sr));
        float click_coeff = expf(-1.0f / (click_tau_s * (float)sr));

        float sweep_oct = p_env_amt * (2.4f + 1.6f * punch);
        float pitch_curve = powf(inst->pitch_env, 1.45f);
        float inst_hz = clampf(base_hz * powf(2.0f, pitch_curve * sweep_oct) + base_hz * 0.55f * powf(inst->punch_env, 2.0f) * punch, 26.0f, 3600.0f);

        /* Leichte Phasen-Kopplung für Punch-Knack am Einschwingpunkt */
        float fm_mod = inst->punch_env * (0.18f + 0.55f * punch) * sinf((float)(inst->osc_phase * DK_TWO_PI * 2.0));
        inst->osc_phase = wrap_unit_d(inst->osc_phase + (double)inst_hz / sr);
        inst->sub_phase = wrap_unit_d(inst->sub_phase + (double)base_hz / sr);

        float body_sine = sinf((float)(inst->osc_phase * DK_TWO_PI) + fm_mod);
        float body_2nd  = sinf((float)(inst->osc_phase * DK_TWO_PI * 2.0)) * (0.10f + 0.22f * punch);
        float body_raw  = (body_sine + body_2nd) * powf(inst->amp_env, 0.72f);

        float body_cut_hz = clampf(base_hz * (2.2f + tone_norm * 14.0f + inst->punch_env * 8.0f), 75.0f, 6500.0f);
        float body_alpha  = clampf(1.0f - expf(-DK_TWO_PI * body_cut_hz * inv_sr), 0.004f, 0.90f);
        inst->body_lp1 += body_alpha * (body_raw - inst->body_lp1);
        inst->body_lp2 += body_alpha * (inst->body_lp1 - inst->body_lp2);

        /* Reiner Sub-Körper auf der Grundfrequenz für tiefen, stabilen Druck */
        float sub_raw = sinf((float)(inst->sub_phase * DK_TWO_PI)) * powf(inst->amp_env, 0.65f);
        float sub_alpha = clampf(DK_TWO_PI * 105.0f * inv_sr, 0.002f, 0.25f);
        inst->sub_lp += sub_alpha * (sub_raw - inst->sub_lp);

        /* Geformter Click-/Transient-Impuls */
        float n = rng_unit(inst);
        float clp_a = clampf(DK_TWO_PI * (1400.0f + tone_norm * 5500.0f) * inv_sr, 0.02f, 0.95f);
        float chp_a = clampf(DK_TWO_PI * (180.0f + tone_norm * 450.0f) * inv_sr, 0.002f, 0.30f);
        inst->click_lp += clp_a * (n - inst->click_lp);
        inst->click_hp += chp_a * (inst->click_lp - inst->click_hp);
        float click_band = inst->click_lp - inst->click_hp;
        float transient = click_band * inst->click_env * (click_amt * 0.75f);

        float mixed = inst->body_lp2 * (0.68f + 0.25f * punch)
                    + inst->sub_lp * (0.42f + 0.78f * sub_weight)
                    + transient;

        float sat = soft_sat(mixed, drive);
        float dc = sat - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = sat;
        inst->dc_y_l = dc;

        float norm_lvl = clampf(level / 1.5f, 0.0f, 1.0f);
        float out_gain = (norm_lvl <= 0.01f) ? 0.0f : (powf(norm_lvl, 0.72f) * inst->velocity * 1.90f);
        float final_s = soft_limit(dc * out_gain, 0.88f);

        out_l[i] = final_s;
        if (out_r) {
            out_r[i] = final_s;
        }

        inst->amp_env   *= amp_coeff;
        inst->pitch_env *= pitch_coeff;
        inst->punch_env *= punch_coeff;
        inst->click_env *= click_coeff;
    }

    (void)inst->dc_x_r;
    (void)inst->dc_y_r;
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_dk_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    dk_create,
    dk_destroy,
    dk_reset,
    dk_set_sample_rate,
    dk_get_io_spec,
    dk_get_param_count,
    dk_get_param_info,
    dk_set_param,
    dk_get_param,
    dk_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_dk_api;
}
