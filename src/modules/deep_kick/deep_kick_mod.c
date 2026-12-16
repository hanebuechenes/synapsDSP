#include "synaps_dsp.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEEP_TWO_PI 6.28318530717958647692f

typedef struct deep_rng_s {
    uint64_t state;
} deep_rng_t;

static inline void deep_rng_seed(deep_rng_t* rng, uint64_t s) {
    rng->state = (s != 0ULL) ? s : 0xD1B54A32D192ED03ULL;
}

static inline uint64_t deep_rng_next_u64(deep_rng_t* rng) {
    uint64_t x = rng->state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng->state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline float deep_rng_next_unit(deep_rng_t* rng) {
    const uint32_t top = (uint32_t)(deep_rng_next_u64(rng) >> 40);
    return ((float)top / 8388608.0f) - 1.0f;
}

static inline float deep_clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float deep_midi_to_hz(float note) {
    const float clamped = deep_clampf(note, 0.0f, 127.0f);
    return 440.0f * powf(2.0f, (clamped - 69.0f) / 12.0f);
}

static inline float deep_soft_sat(float x, float drive) {
    if (!isfinite(x)) return 0.0f;
    const float g = 1.0f + deep_clampf(drive, 0.0f, 1.0f) * 4.0f;
    const float y = tanhf(x * g);
    return isfinite(y) ? y : 0.0f;
}

static inline void deep_write_mono_to_outputs(
    float sample,
    float gain,
    float* out_l,
    float* out_r,
    uint32_t idx
) {
    float v = sample * gain;
    if (!isfinite(v)) v = 0.0f;
    v = deep_clampf(v, -1.0f, 1.0f);
    out_l[idx] = v;
    if (out_r) {
        out_r[idx] = v;
    }
}

typedef enum deep_kick_param_id_e {
PARAM_NOTE = 0,
        PARAM_DECAY,
        PARAM_PITCH_ENV,
        PARAM_PITCH_DECAY,
        PARAM_TONE,
        PARAM_DRIVE,
        PARAM_CLICK,
        PARAM_LEVEL,
        PARAM_COUNT
} deep_kick_param_id_t;

typedef struct synaps_dsp_instance {
    float sr;
    uint32_t max_block;
    float params[PARAM_COUNT];
    float pitch_cv;
    float velocity;
    int gate_high;
    double phase;
    float amp_env;
    float pitch_env;
    float click_env;
    float lp_state;
    deep_rng_t rng;
} synaps_dsp_instance_t;

static void deep_kick_retrigger(synaps_dsp_instance_t* inst, float vel);
static float deep_kick_clamp_p(synaps_dsp_instance_t* inst, uint32_t idx, float v);
static void deep_kick_reset_state(synaps_dsp_instance_t* inst, uint64_t seed);
static void deep_kick_handle_events(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx);
static synaps_dsp_status_t deep_kick_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx);

static void deep_kick_retrigger(synaps_dsp_instance_t* inst, float vel) {
        inst->velocity = deep_clampf(vel, 0.05f, 1.0f);
        inst->amp_env = 1.0f;
        inst->pitch_env = 1.0f;
        inst->click_env = 1.0f;
        inst->phase = 0.0;
    
}

static float deep_kick_clamp_p(synaps_dsp_instance_t* inst, uint32_t idx, float v) {
    (void)inst;
        if (!isfinite(v)) return 0.0f;
        if (idx == PARAM_NOTE) return deep_clampf(v, 0.0f, 127.0f);
        if (idx == PARAM_LEVEL) return deep_clampf(v, 0.0f, 1.5f);
        return deep_clampf(v, 0.0f, 1.0f);
    
}

static void deep_kick_reset_state(synaps_dsp_instance_t* inst, uint64_t seed) {
        deep_rng_seed(&inst->rng, seed);
        inst->phase = 0.0;
        inst->amp_env = 0.0f;
        inst->pitch_env = 0.0f;
        inst->click_env = 0.0f;
        inst->lp_state = 0.0f;
        inst->pitch_cv = 0.0f;
        inst->gate_high = 0;
    
}

static void deep_kick_handle_events(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
        if (!ctx || !ctx->events || ctx->num_events == 0) return;
        for (uint32_t i = 0; i < ctx->num_events; ++i) {
            const synaps_dsp_event_t* ev_p = &ctx->events[i];
            switch (ev_p->type) {
                case SYNAPS_DSP_EVENT_NOTE_ON:
                    if (ev_p->data2 > 0) {
                        inst->params[PARAM_NOTE] = deep_clampf((ev_p->data1), 0.0f, 127.0f);
                        inst->gate_high = 1;
                        deep_kick_retrigger(inst, (ev_p->data2) / 127.0f);
                    } else {
                        inst->gate_high = 0;
                    }
                    break;
                case SYNAPS_DSP_EVENT_NOTE_OFF:
                    inst->gate_high = 0;
                    break;
                case SYNAPS_DSP_EVENT_GATE: {
                    const int high = (ev_p->value > 0.5f) || (ev_p->data2 > 0);
                    if (high && !inst->gate_high) {
                        deep_kick_retrigger(inst, (ev_p->value > 0.0f) ? ev_p->value : 0.85f);
                    }
                    inst->gate_high = high;
                    break;
                }
                case SYNAPS_DSP_EVENT_PITCH_CV:
                    if (isfinite(ev_p->value)) {
                        inst->pitch_cv = deep_clampf(ev_p->value, -48.0f, 48.0f);
                    }
                    break;
                case SYNAPS_DSP_EVENT_CC:
                    if (ev_p->data1 >= 0 && (ev_p->data1) < PARAM_COUNT) {
                        const uint32_t p = (ev_p->data1);
                        inst->params[p] = deep_kick_clamp_p(inst, p, ev_p->value);
                    }
                    break;
                default:
                    break;
            }
        }
    
}

static synaps_dsp_status_t deep_kick_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {



        if (!ctx || !ctx->audio_out || ctx->num_frames == 0) {
            return SYNAPS_DSP_ERR_INVALID_ARG;
        }
        float* out_l = ctx->audio_out[0];
        float* out_r = ctx->audio_out[1];
        if (!out_l) return SYNAPS_DSP_ERR_INVALID_ARG;

        const float eff_sr = (ctx->sample_rate > 0.0) ? (ctx->sample_rate) : inst->sr;
        deep_kick_handle_events(inst, ctx);

        const float mod_note = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][0] * 12.0f : 0.0f;
        const float mod_dec = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][0] : 0.0f;
        const float mod_pitch = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][0] : 0.0f;
        const float mod_tone = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][0] : 0.0f;

        const float base_hz = deep_midi_to_hz(inst->params[PARAM_NOTE] + inst->pitch_cv + mod_note);
        const float dec_norm = deep_clampf(inst->params[PARAM_DECAY] + mod_dec, 0.0f, 1.0f);
        const float p_env_amt = deep_clampf(inst->params[PARAM_PITCH_ENV] + mod_pitch, 0.0f, 1.0f);
        const float tone_norm = deep_clampf(inst->params[PARAM_TONE] + mod_tone, 0.0f, 1.0f);

        const float amp_tau_s = 0.06f + powf(dec_norm, 2.0f) * 1.40f;
        const float pitch_tau_s = 0.006f + powf(inst->params[PARAM_PITCH_DECAY], 1.7f) * 0.12f;
        const float click_tau_s = 0.0015f + tone_norm * 0.008f;

        const float amp_decay_coeff = expf(-1.0f / (amp_tau_s * eff_sr));
        const float pitch_decay_coeff = expf(-1.0f / (pitch_tau_s * eff_sr));
        const float click_decay_coeff = expf(-1.0f / (click_tau_s * eff_sr));

        const float sweep_octaves = p_env_amt * 3.5f;
        const float lp_alpha = deep_clampf(0.04f + tone_norm * 0.55f, 0.01f, 0.90f);
        const float click_gain = inst->params[PARAM_CLICK] * 0.65f;
        const float gain = inst->params[PARAM_LEVEL] * inst->velocity;

        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            const float inst_hz = base_hz * powf(2.0f, inst->pitch_env * sweep_octaves);
            inst->phase += (inst_hz) / (eff_sr);
            if (inst->phase >= 1.0) inst->phase -= floorf(inst->phase);

            const float body = sinf((inst->phase) * DEEP_TWO_PI) * inst->amp_env;
            const float noise = deep_rng_next_unit(&inst->rng);
            inst->lp_state += lp_alpha * (noise - inst->lp_state);
            const float transient = inst->lp_state * inst->click_env * click_gain;

            const float mixed = deep_soft_sat(body + transient, inst->params[PARAM_DRIVE]);
            deep_write_mono_to_outputs(mixed, gain, out_l, out_r, i);

            inst->amp_env *= amp_decay_coeff;
            inst->pitch_env *= pitch_decay_coeff;
            inst->click_env *= click_decay_coeff;
        }

        return SYNAPS_DSP_OK;
    
}

static synaps_dsp_status_t api_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* d = (synaps_dsp_instance_t*)calloc(1u, sizeof(synaps_dsp_instance_t));
    if (!d) return SYNAPS_DSP_ERR_ALLOC;
    d->params[0] = 33.0f;
    d->params[1] = 0.55f;
    d->params[2] = 0.55f;
    d->params[3] = 0.30f;
    d->params[4] = 0.35f;
    d->params[5] = 0.25f;
    d->params[6] = 0.20f;
    d->params[7] = 0.85f;
    d->velocity = 0.85f;
    d->sr = (sample_rate);
    d->max_block = (max_block_size > 0) ? max_block_size : 4096;
    deep_kick_reset_state(d, 0x9E3779B97F4A7C15ULL);
    *out_inst = d;
    return SYNAPS_DSP_OK;

}

static void api_destroy(synaps_dsp_instance_t* inst) {
    free(inst);

}

static synaps_dsp_status_t api_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    deep_kick_reset_state(inst, seed);
    return SYNAPS_DSP_OK;

}

static synaps_dsp_status_t api_set_sample_rate(synaps_dsp_instance_t* inst, double sample_rate, uint32_t max_block_size) {
    if (!inst || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = (sample_rate);
    if (max_block_size > 0) inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;

}

static void api_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
    out_spec->mod_inputs = 4;
    out_spec->mod_outputs = 0;
    out_spec->max_block_size = inst ? inst->max_block : 4096;

}

static uint32_t api_get_param_count(const synaps_dsp_instance_t* inst) {
    (void)inst;
    return PARAM_COUNT;

}

static synaps_dsp_status_t api_get_param_info(const synaps_dsp_instance_t* inst, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)inst;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char* const kIds[PARAM_COUNT] = {
        "note", "decay", "inst->pitch_env", "pitch_decay", "tone", "drive", "click", "level"
    };
    static const char* const kUnits[PARAM_COUNT] = {
        "midi", "", "", "", "", "", "", ""
    };
    static const float kMin[PARAM_COUNT] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    static const float kMax[PARAM_COUNT] = {127.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.5f};
    static const float kDef[PARAM_COUNT] = {33.0f, 0.55f, 0.55f, 0.30f, 0.35f, 0.25f, 0.20f, 0.85f};
    static const float kStep[PARAM_COUNT] = {1.0f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f};

    memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    snprintf(out_info->id, sizeof(out_info->id), "%s", kIds[index]);
    snprintf(out_info->name, sizeof(out_info->name), "%s", kIds[index]);
    snprintf(out_info->unit, sizeof(out_info->unit), "%s", kUnits[index]);
    snprintf(out_info->group, sizeof(out_info->group), "%s", "deep_kick");
    out_info->min_val = kMin[index];
    out_info->max_val = kMax[index];
    out_info->default_val = kDef[index];
    out_info->step_val = kStep[index];
    out_info->curve = SYNAPS_DSP_CURVE_LINEAR;
    out_info->flags = SYNAPS_DSP_PARAM_NONE;
    return SYNAPS_DSP_OK;

}

static synaps_dsp_status_t api_set_param(synaps_dsp_instance_t* inst, uint32_t index, float value) {
    if (!inst || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[index] = deep_kick_clamp_p(inst, index, value);
    return SYNAPS_DSP_OK;

}

static float api_get_param(const synaps_dsp_instance_t* inst, uint32_t index) {
    if (!inst || index >= PARAM_COUNT) return 0.0f;
    return inst->params[index];

}

static synaps_dsp_status_t api_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    return deep_kick_process(inst, ctx);

}

static const synaps_dsp_api_t kApi = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    api_create,
    api_destroy,
    api_reset,
    api_set_sample_rate,
    api_get_io_spec,
    api_get_param_count,
    api_get_param_info,
    api_set_param,
    api_get_param,
    api_process

};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &kApi;
}
