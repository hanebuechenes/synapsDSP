#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FF_TWO_PI 6.28318530717958647692f
#define FF_VOICES 4u
#define FF_DEFAULT_SEED 1337ULL
#define FF_MAX_ROOM_SEC 1.65f

typedef enum ff_param_idx {
    PARAM_FIELD_HZ = 0,
    PARAM_SPIKE_DENS,
    PARAM_VISCOSITY,
    PARAM_FLUX_MOD,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_GLIDE_AMT,
    PARAM_RESO_Q,
    PARAM_ROOM_FB,
    PARAM_HP_HZ,
    PARAM_LEVEL,
    PARAM_COUNT
} ff_param_idx_t;

typedef struct ff_biquad {
    double sr;
    float b0, b1, b2, a1, a2;
    float x1, x2, y1, y2;
} ff_biquad_t;

typedef struct ff_voice {
    float ph;
    float ph2;
    float glide_ph;
    float az_ph;
    float el_ph;
    float drop_env;
    float lp;
    ff_biquad_t bp;
} ff_voice_t;

typedef struct ff_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    ff_voice_t voices[FF_VOICES];
    float field_lfo_slow;
    float field_lfo_mid;
    float wobble_walk;
    float event_accum;
    float next_event_at;
    float spike_pulse;
    float ripple_pulse;

    float* room_l;
    float* room_r;
    uint32_t room_len;
    uint32_t room_idx;

    float out_lp_l;
    float out_lp_r;
    float out_hp_l;
    float out_hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} ff_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u,  "field_hz",   "Field Hz",   "Hz", "Core",   35.0f, 1800.0f, 240.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u,  "spike_dens", "Spike Dens", "",   "Fluid",   0.0f,    1.0f,   0.62f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u,  "viscosity",  "Viscosity",  "",   "Fluid",   0.0f,    1.0f,   0.54f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u,  "flux_mod",   "Flux Mod",   "",   "Motion",  0.0f,    1.0f,   0.58f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u,  "space",      "Space",      "",   "Space",   0.0f,    1.0f,   0.64f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u,  "stereo_w",   "Stereo W",   "",   "Space",   0.0f,    1.0f,   0.82f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u,  "glide_amt",  "Glide Amt",  "",   "Motion",  0.0f,    1.0f,   0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u,  "reso_q",     "Reso Q",     "",   "Fluid",   0.0f,    1.0f,   0.48f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u,  "room_fb",    "Room FB",    "",   "Space",   0.0f,    1.0f,   0.46f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u,  "hp_hz",      "HP Hz",      "Hz", "Filter", 20.0f,  240.0f,  26.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 10u, "level",      "Level",      "",   "Output",  0.0f,    1.0f,   0.74f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static float clampf(float v, float lo, float hi) {
    if (isnan(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, FF_TWO_PI);
    if (x < 0.0f) x += FF_TWO_PI;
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

static uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static float rng01(ff_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static float rng_signed(ff_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static void biquad_init(ff_biquad_t* bq, double sr) {
    memset(bq, 0, sizeof(*bq));
    bq->sr = (sr > 0.0) ? sr : 48000.0;
    bq->b0 = 1.0f;
}

static void biquad_set_bp(ff_biquad_t* bq, double sr, float freq, float q) {
    bq->sr = (sr > 0.0) ? sr : bq->sr;
    float f = clampf(freq, 25.0f, (float)(bq->sr * 0.44));
    float safe_q = clampf(q, 0.3f, 18.0f);
    double w0 = (double)FF_TWO_PI * (double)f / bq->sr;
    double cos_w = cos(w0);
    double sin_w = sin(w0);
    double alpha = sin_w / (2.0 * (double)safe_q);
    double a0 = 1.0 + alpha;
    bq->b0 = (float)(alpha / a0);
    bq->b1 = 0.0f;
    bq->b2 = (float)(-alpha / a0);
    bq->a1 = (float)((-2.0 * cos_w) / a0);
    bq->a2 = (float)((1.0 - alpha) / a0);
}

static float biquad_step(ff_biquad_t* bq, float x) {
    float s = isfinite(x) ? x : 0.0f;
    float y = bq->b0 * s + bq->b1 * bq->x1 + bq->b2 * bq->x2 - bq->a1 * bq->y1 - bq->a2 * bq->y2;
    bq->x2 = bq->x1;
    bq->x1 = s;
    bq->y2 = bq->y1;
    bq->y1 = isfinite(y) ? y : 0.0f;
    return bq->y1;
}

static void ff_trigger_flux(ff_inst_t* inst, float strength) {
    float s = clampf(strength, 0.2f, 1.35f);
    uint32_t v_pick = (uint32_t)(rng01(inst) * (float)FF_VOICES) % FF_VOICES;
    float keep_drop = inst->voices[v_pick].drop_env * 0.45f;
    inst->voices[v_pick].drop_env = clampf((keep_drop > s) ? keep_drop : s, 0.3f, 1.0f);
    inst->spike_pulse = clampf(inst->spike_pulse * 0.45f + s * 0.80f, 0.15f, 1.0f);
    inst->ripple_pulse = clampf(inst->ripple_pulse * 0.45f + s * 0.85f, 0.2f, 1.0f);
    inst->next_event_at = clampf(0.08f + rng01(inst) * 0.45f, 0.05f, 0.85f);
}

static void ff_reset_state(ff_inst_t* inst, uint64_t seed) {
    static const float init_ph[FF_VOICES]    = { 0.2f, 1.7f, 3.1f, 4.6f };
    static const float init_ph2[FF_VOICES]   = { 1.1f, 2.6f, 0.5f, 3.8f };
    static const float init_glide[FF_VOICES] = { 0.4f, 1.9f, 3.4f, 4.8f };
    static const float init_az[FF_VOICES]    = { 0.4f, 2.2f, 3.9f, 5.1f };
    static const float init_el[FF_VOICES]    = { 0.9f, 1.5f, 2.8f, 4.2f };
    static const float init_drop[FF_VOICES]  = { 0.65f, 0.75f, 0.55f, 0.65f };

    inst->seed = (seed != 0ULL) ? seed : FF_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    for (uint32_t v = 0u; v < FF_VOICES; ++v) {
        inst->voices[v].ph = wrap_two_pi(init_ph[v]);
        inst->voices[v].ph2 = wrap_two_pi(init_ph2[v]);
        inst->voices[v].glide_ph = wrap_two_pi(init_glide[v]);
        inst->voices[v].az_ph = wrap_two_pi(init_az[v]);
        inst->voices[v].el_ph = wrap_two_pi(init_el[v]);
        inst->voices[v].drop_env = init_drop[v];
        inst->voices[v].lp = 0.0f;
        biquad_init(&inst->voices[v].bp, inst->sr);
    }

    inst->field_lfo_slow = wrap_two_pi(rng01(inst) * FF_TWO_PI);
    inst->field_lfo_mid = wrap_two_pi(rng01(inst) * FF_TWO_PI);
    inst->wobble_walk = 0.0f;
    inst->event_accum = 0.0f;
    inst->next_event_at = 0.16f;
    inst->spike_pulse = 0.55f;
    inst->ripple_pulse = 0.60f;

    inst->room_idx = 0u;
    if (inst->room_l && inst->room_len > 0u) {
        memset(inst->room_l, 0, (size_t)inst->room_len * sizeof(float));
    }
    if (inst->room_r && inst->room_len > 0u) {
        memset(inst->room_r, 0, (size_t)inst->room_len * sizeof(float));
    }

    inst->out_lp_l = 0.0f;
    inst->out_lp_r = 0.0f;
    inst->out_hp_l = 0.0f;
    inst->out_hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    ff_trigger_flux(inst, 0.95f);
}

static synaps_dsp_status_t ff_realloc_room(ff_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)FF_MAX_ROOM_SEC);
    if (len < 32768u) len = 32768u;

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

static synaps_dsp_status_t ff_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }

    ff_inst_t* inst = (ff_inst_t*)calloc(1, sizeof(ff_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;

    if (ff_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }

    ff_reset_state(inst, FF_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void ff_destroy(synaps_dsp_instance_t* instance) {
    ff_inst_t* inst = (ff_inst_t*)instance;
    if (!inst) return;
    free(inst->room_l);
    free(inst->room_r);
    free(inst);
}

static synaps_dsp_status_t ff_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ff_reset_state((ff_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ff_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ff_inst_t* inst = (ff_inst_t*)instance;
    if (ff_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    ff_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void ff_get_io_spec(const synaps_dsp_instance_t* instance,
                          synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const ff_inst_t* inst = (const ff_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t ff_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t ff_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ff_set_param(synaps_dsp_instance_t* instance,
                                      uint32_t index,
                                      float value) {
    if (!instance || index >= PARAM_COUNT || isnan(value) || isinf(value)) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ff_inst_t* inst = (ff_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float ff_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    const ff_inst_t* inst = (const ff_inst_t*)instance;
    return inst->params[index];
}

static synaps_dsp_status_t ff_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                ff_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                ff_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                ff_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    ff_inst_t* inst = (ff_inst_t*)instance;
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

    float cfg_field_hz   = clampf(inst->params[PARAM_FIELD_HZ], 35.0f, 1800.0f);
    float cfg_spike_dens = clampf(inst->params[PARAM_SPIKE_DENS], 0.0f, 1.0f);
    float cfg_viscosity  = clampf(inst->params[PARAM_VISCOSITY], 0.0f, 1.0f);
    float cfg_flux_mod   = clampf(inst->params[PARAM_FLUX_MOD], 0.0f, 1.0f);
    float cfg_space      = clampf(inst->params[PARAM_SPACE], 0.0f, 1.0f);
    float cfg_stereo_w   = clampf(inst->params[PARAM_STEREO_W], 0.0f, 1.0f);
    float cfg_glide_amt  = clampf(inst->params[PARAM_GLIDE_AMT], 0.0f, 1.0f);
    float cfg_reso_q     = clampf(inst->params[PARAM_RESO_Q], 0.0f, 1.0f);
    float cfg_room_fb    = clampf(inst->params[PARAM_ROOM_FB], 0.0f, 1.0f);
    float cfg_hp_hz      = clampf(inst->params[PARAM_HP_HZ], 20.0f, 240.0f);

    inst->field_lfo_slow = wrap_two_pi(inst->field_lfo_slow + FF_TWO_PI * (0.06f + cfg_flux_mod * 0.28f) * block_sec);
    inst->field_lfo_mid  = wrap_two_pi(inst->field_lfo_mid  + FF_TWO_PI * (0.22f + cfg_flux_mod * 1.35f + (1.0f - cfg_viscosity) * 0.8f) * block_sec);
    float slow_mod = sinf(inst->field_lfo_slow);
    float mid_mod  = sinf(inst->field_lfo_mid);

    float walk_step = (0.14f + 0.42f * cfg_flux_mod) * sqrtf(clampf(block_sec * 10.0f, 0.0f, 4.0f));
    float walk_target = clampf(inst->wobble_walk + rng_signed(inst) * walk_step, -1.0f, 1.0f);
    float walk_tau = (0.025f + cfg_viscosity * 0.24f > 0.015f) ? (0.025f + cfg_viscosity * 0.24f) : 0.015f;
    inst->wobble_walk += (walk_target - inst->wobble_walk) * clampf(1.0f - expf(-block_sec / walk_tau), 0.02f, 0.75f);
    float fluid_flow = slow_mod * 0.50f + mid_mod * 0.35f + inst->wobble_walk * 0.35f;

    inst->event_accum += block_sec * (0.50f + cfg_flux_mod * 3.0f + (1.0f - cfg_viscosity) * 1.0f);
    if (inst->event_accum >= inst->next_event_at) {
        inst->event_accum = 0.0f;
        ff_trigger_flux(inst, 0.45f + 0.60f * rng01(inst));
    }

    float visc_tau = 0.0005f + powf(cfg_viscosity, 1.35f) * 0.018f;
    float visc_alpha = clampf(1.0f - expf(-block_sec / ((visc_tau > 0.0003f) ? visc_tau : 0.0003f)), 0.01f, 0.88f);

    float drop_tau = 0.06f + cfg_viscosity * 0.65f + (1.0f - cfg_flux_mod) * 0.18f;
    float drop_decay = expf(-block_sec / ((drop_tau > 0.04f) ? drop_tau : 0.04f));
    float spike_tau = 0.025f + (1.0f - cfg_viscosity) * 0.16f;
    float spike_decay = expf(-block_sec / ((spike_tau > 0.015f) ? spike_tau : 0.015f));

    static const float ratios[FF_VOICES]     = { 0.5f, 1.0f, 1.5f, 2.0f };
    static const float mod_ratios[FF_VOICES] = { 1.5f, 2.0f, 2.5f, 3.0f };

    float inc_v[FF_VOICES];
    float inc_m[FF_VOICES];
    int32_t itd_samples[FF_VOICES];
    float g_l[FF_VOICES];
    float g_r[FF_VOICES];
    float elev[FF_VOICES];

    for (uint32_t v_idx = 0u; v_idx < FF_VOICES; ++v_idx) {
        ff_voice_t* v = &inst->voices[v_idx];
        float f_idx = (float)v_idx;

        v->glide_ph = wrap_two_pi(v->glide_ph + FF_TWO_PI * (0.12f + f_idx * 0.07f + cfg_flux_mod * 0.55f) * block_sec);
        v->az_ph    = wrap_two_pi(v->az_ph    + FF_TWO_PI * (0.04f + f_idx * 0.02f + cfg_flux_mod * 0.12f) * block_sec);
        v->el_ph    = wrap_two_pi(v->el_ph    + FF_TWO_PI * (0.03f + f_idx * 0.015f + cfg_flux_mod * 0.09f) * block_sec);

        float az = sinf(v->az_ph + fluid_flow * 0.25f) * (0.35f + cfg_stereo_w * 0.95f);
        float depth = 0.5f + 0.5f * cosf(v->az_ph);
        float el = sinf(v->el_ph);

        float az_c = clampf(az, -1.0f, 1.0f);
        itd_samples[v_idx] = (int32_t)lrintf(az_c * (float)sr * 0.0008f);
        float pan = clampf(0.5f + 0.44f * az_c, 0.04f, 0.96f);
        g_l[v_idx] = cosf(pan * (float)M_PI * 0.5f) * (0.58f + 0.42f * depth);
        g_r[v_idx] = sinf(pan * (float)M_PI * 0.5f) * (0.58f + 0.42f * depth);
        elev[v_idx] = el;

        float glide_curve = sinf(v->glide_ph) * 0.65f + slow_mod * 0.35f;
        float glide_exp = glide_curve * (0.04f + 0.34f * cfg_glide_amt * (0.4f + 0.6f * cfg_flux_mod)) * (0.4f + 0.6f * v->drop_env);
        float glide_factor = powf(2.0f, glide_exp);
        float f_v = clampf(cfg_field_hz * ratios[v_idx] * glide_factor * (1.0f + inst->wobble_walk * 0.015f), 24.0f, 3200.0f);
        float f_m = clampf(f_v * mod_ratios[v_idx] * (0.9f + 0.25f * mid_mod * cfg_flux_mod), 40.0f, 6800.0f);

        float bp_freq = clampf(f_v * (1.4f + cfg_spike_dens * 2.2f + el * 0.35f + fluid_flow * 0.35f), 70.0f, 5200.0f);
        float bp_q = clampf(1.0f + cfg_viscosity * 3.2f + cfg_reso_q * 5.2f + cfg_spike_dens * 1.2f, 0.8f, 12.0f);
        biquad_set_bp(&v->bp, sr, bp_freq, bp_q);

        inc_v[v_idx] = FF_TWO_PI * f_v * inv_sr;
        inc_m[v_idx] = FF_TWO_PI * f_m * inv_sr;
    }

    uint32_t room_len = inst->room_len;
    float max_tap = (float)(room_len - 64u);
    uint32_t tap_early_l = (uint32_t)clampf((float)sr * (0.03f + 0.14f * cfg_space), 24.0f, max_tap);
    uint32_t tap_early_r = (uint32_t)clampf((float)sr * (0.055f + 0.19f * cfg_space), 24.0f, max_tap);
    uint32_t tap_late_l  = (uint32_t)clampf((float)sr * (0.22f + 0.62f * cfg_space), 64.0f, max_tap);
    uint32_t tap_late_r  = (uint32_t)clampf((float)sr * (0.31f + 0.78f * cfg_space), 64.0f, max_tap);

    float fb = clampf(0.12f + cfg_space * 0.28f * (0.4f + 0.6f * cfg_viscosity) + 0.28f * cfg_room_fb, 0.0f, 0.66f);
    float wet = clampf(0.16f + cfg_space * 0.56f, 0.0f, 0.66f);
    float dry = 1.0f - 0.15f * wet;

    float param_smooth_coeff = clampf(FF_TWO_PI * 25.0f * inv_sr, 0.0008f, 0.20f);
    float out_hp_alpha = clampf(FF_TWO_PI * cfg_hp_hz * inv_sr, 0.0005f, 0.16f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * param_smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        float field_hz   = clampf(inst->smooth[PARAM_FIELD_HZ] * powf(2.0f, clampf(cv0 * 0.32f, -0.55f, 0.55f)), 35.0f, 1800.0f);
        float spike_dens = clampf(inst->smooth[PARAM_SPIKE_DENS] + cv1 * 0.14f, 0.0f, 1.0f);
        float viscosity  = clampf(inst->smooth[PARAM_VISCOSITY] + cv2 * 0.12f, 0.0f, 1.0f);
        float flux_mod   = clampf(inst->smooth[PARAM_FLUX_MOD] + cv1 * 0.10f, 0.0f, 1.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL] + cv3 * 0.05f, 0.0f, 1.0f);

        float hz_scale = (cfg_field_hz > 1.0f) ? (field_hz / cfg_field_hz) : 1.0f;
        float dens_delta = spike_dens - cfg_spike_dens;
        float visc_delta = viscosity - cfg_viscosity;
        float flux_delta = flux_mod - cfg_flux_mod;

        inst->spike_pulse *= spike_decay;
        inst->ripple_pulse *= drop_decay;

        float mix_v_l = 0.0f;
        float mix_v_r = 0.0f;

        for (uint32_t v_idx = 0u; v_idx < FF_VOICES; ++v_idx) {
            ff_voice_t* v = &inst->voices[v_idx];
            v->drop_env *= drop_decay;

            float v_inc_v = clampf(inc_v[v_idx] * hz_scale, 0.0f, FF_TWO_PI * 0.45f);
            float v_inc_m = clampf(inc_m[v_idx] * hz_scale * (1.0f + 0.15f * flux_delta), 0.0f, FF_TWO_PI * 0.45f);
            v->ph  = wrap_two_pi(v->ph  + v_inc_v);
            v->ph2 = wrap_two_pi(v->ph2 + v_inc_m);

            float fm_depth = (0.35f + 0.95f * clampf(flux_mod, 0.0f, 1.2f)) * (0.4f + 0.6f * v->drop_env);
            float liquid_wave = sinf(v->ph + sinf(v->ph2) * fm_depth);
            float capillary = sinf(v->ph2 + liquid_wave * (1.1f + 0.8f * viscosity)) * (0.18f + 0.34f * flux_mod);

            float spike_pow = 1.6f + (1.0f - viscosity) * 1.8f;
            float spike_shape = powf(fabsf(sinf(v->ph2 * 1.5f + liquid_wave * 1.4f)), spike_pow);
            float ferro_spike = (spike_shape * 2.0f - 1.0f) * (0.08f + 0.34f * spike_dens * (0.25f + 0.75f * v->drop_env));

            float hit_prob = 0.00015f + powf(spike_dens, 1.5f) * 0.004f * (0.2f + 0.8f * inst->spike_pulse);
            float micro_hit = 0.0f;
            if (rng01(inst) < hit_prob) {
                micro_hit = rng_signed(inst) * 0.25f * spike_dens * (1.0f - viscosity * 0.5f);
            }

            float raw_voice = soft_clip((liquid_wave * 0.64f + capillary + ferro_spike + micro_hit) * (0.55f + 0.45f * v->drop_env), 0.84f);
            v->lp += visc_alpha * (raw_voice - v->lp);
            float viscous_body = raw_voice * (1.0f - viscosity * 0.74f) + v->lp * (0.26f + viscosity * 0.74f);

            float res_body = biquad_step(&v->bp, viscous_body) * (0.34f + 0.32f * spike_dens);
            float voice_out = soft_clip((viscous_body * 0.74f + res_body) * (0.52f / (float)FF_VOICES), 0.82f);

            int32_t d_l = itd_samples[v_idx];
            uint32_t lag_l = (d_l > 0) ? (uint32_t)d_l : 0u;
            uint32_t lag_r = (d_l < 0) ? (uint32_t)(-d_l) : 0u;
            if (lag_l >= room_len) lag_l = room_len - 1u;
            if (lag_r >= room_len) lag_r = room_len - 1u;

            float dly_l = inst->room_l[(inst->room_idx + room_len - lag_l) % room_len];
            float dly_r = inst->room_r[(inst->room_idx + room_len - lag_r) % room_len];

            float elev_bal = 1.0f + elev[v_idx] * 0.12f * cfg_stereo_w;
            mix_v_l += (voice_out * 0.72f + dly_l * 0.28f) * g_l[v_idx] * elev_bal;
            mix_v_r += (voice_out * 0.72f + dly_r * 0.28f) * g_r[v_idx] * (2.0f - elev_bal);
        }

        float r_early_l = inst->room_l[(inst->room_idx + room_len - tap_early_l) % room_len];
        float r_early_r = inst->room_r[(inst->room_idx + room_len - tap_early_r) % room_len];
        float r_late_l  = inst->room_l[(inst->room_idx + room_len - tap_late_l)  % room_len];
        float r_late_r  = inst->room_r[(inst->room_idx + room_len - tap_late_r)  % room_len];

        float hall_l = r_early_l * 0.42f + r_late_l * 0.58f;
        float hall_r = r_early_r * 0.42f + r_late_r * 0.58f;

        inst->room_l[inst->room_idx] = soft_clip(mix_v_l * 0.56f + hall_r * fb * 0.7f + hall_l * fb * 0.3f, 0.82f);
        inst->room_r[inst->room_idx] = soft_clip(mix_v_r * 0.56f + hall_l * fb * 0.7f + hall_r * fb * 0.3f, 0.82f);
        inst->room_idx = (inst->room_idx + 1u) % room_len;

        float comb_l = mix_v_l * dry + hall_l * wet;
        float comb_r = mix_v_r * dry + hall_r * wet;

        float out_lp_hz = clampf(850.0f + spike_dens * 6400.0f + inst->ripple_pulse * 1400.0f + fluid_flow * 750.0f, 350.0f, 10500.0f);
        float out_lp_alpha = clampf((FF_TWO_PI * out_lp_hz) / ((float)sr + FF_TWO_PI * out_lp_hz), 0.01f, 0.88f);

        inst->out_lp_l += out_lp_alpha * (comb_l - inst->out_lp_l);
        inst->out_lp_r += out_lp_alpha * (comb_r - inst->out_lp_r);

        inst->out_hp_l += out_hp_alpha * (inst->out_lp_l - inst->out_hp_l);
        inst->out_hp_r += out_hp_alpha * (inst->out_lp_r - inst->out_hp_r);

        float pre_l = inst->out_lp_l - inst->out_hp_l * 0.35f;
        float pre_r = inst->out_lp_r - inst->out_hp_r * 0.35f;

        float dc_r = expf(-FF_TWO_PI * 20.0f * inv_sr);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = pre_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = pre_r;
        inst->dc_y_r = dc_r_val;

        float mod_gain_trim = clampf(1.0f + dens_delta * 0.08f + visc_delta * 0.05f + flux_delta * 0.06f, 0.70f, 1.30f);
        float out_gain = (level_norm <= 0.01f) ? 0.0f : (powf(level_norm, 0.72f) * 1.25f * mod_gain_trim);

        out_l[i] = soft_clip(dc_l * out_gain, 0.72f);
        out_r[i] = soft_clip(dc_r_val * out_gain, 0.72f);
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_ff_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ff_create,
    ff_destroy,
    ff_reset,
    ff_set_sample_rate,
    ff_get_io_spec,
    ff_get_param_count,
    ff_get_param_info,
    ff_set_param,
    ff_get_param,
    ff_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_ff_api;
}
