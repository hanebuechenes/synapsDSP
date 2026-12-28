#include "synaps_dsp.h"

#include "synaps_adda.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TEC_TWO_PI       6.28318530717958647692f
#define TEC_DEFAULT_SEED 1337ULL
#define TEC_MAX_ECHO_SEC 2.40f
#define TEC_MODAL_CNT    4u

typedef enum tec_param_idx {
    PARAM_DRIFT_RT = 0,
    PARAM_PLATE_HZ,
    PARAM_MAGMA_BL,
    PARAM_SCREE_LP,
    PARAM_SPACE,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} tec_param_idx_t;

typedef struct tec_modal_res {
    float y1;
    float y2;
} tec_modal_res_t;

typedef struct tec_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Tektonische Zustände: lange Ruhephasen, schwere Massen & seltene Rupturen */
    float stress;
    float slip_vel;
    float quake_env;
    float rupture_burst;
    float quiet_timer;
    float rand_drift_rate;
    float rand_mass_bias;
    float rand_pan_bias;

    float plate_ph;
    float sub_ph;
    float deep_sub_ph;
    float conv_a_ph;
    float conv_b_ph;
    float conv_c_ph;
    float fault_ph;

    /* Modalresonatoren für große Gesteinsmassen & Hohlräume */
    tec_modal_res_t modal_l[TEC_MODAL_CNT];
    tec_modal_res_t modal_r[TEC_MODAL_CNT];

    /* Geröll / Mantel-Konvektion */
    float scree_bp_l;
    float scree_lp_l;
    float scree_bp_r;
    float scree_lp_r;
    float magma_lp_l;
    float magma_lp_r;

    /* Großräumiges Stereo-Diffusor-/Raum-Netzwerk */
    float* echo_l;
    float* echo_r;
    uint32_t echo_len;
    uint32_t echo_idx;

    float room_lp_l;
    float room_lp_r;
    float room_hp_l;
    float room_hp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;

    int last_trig_high;
    float pdc_xl, pdc_yl, pdc_xr, pdc_yr;
    synaps_adda_state_t adda_l;
    synaps_adda_state_t adda_r;
} tec_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "drift_rt", "Drift Rate",   "",    "Tectonics", 0.0f,   1.0f,    0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "plate_hz", "Plate Hz",     "Hz",  "Crust",     26.0f,  90.0f,   38.0f,  0.10f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 2u, "magma_bl", "Magma Boil",   "",    "Mantle",    0.0f,   1.0f,    0.50f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "scree_lp", "Scree Filter", "Hz",  "Fault",     120.0f, 1400.0f, 420.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "space",    "Space",        "",    "Room",      0.0f,   1.0f,    0.62f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "stereo_w", "Stereo Width", "",    "Room",      0.0f,   1.0f,    0.75f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",    "Level",        "",    "Output",    0.0f,   1.0f,    0.76f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

/* Schwere, tief gestaffelte Partial-Verhältnisse für große Massen */
static const float g_modal_ratios[TEC_MODAL_CNT] = {
    0.500f, 1.000f, 1.498f, 2.245f
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap_two_pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, TEC_TWO_PI);
    if (x < 0.0f) x += TEC_TWO_PI;
    return x;
}

static inline float soft_clip(float x, float ceiling) {
    if (!isfinite(x)) return 0.0f;
    float lim = (ceiling > 0.05f) ? ceiling : 0.05f;
    float ax = fabsf(x);
    float knee = lim * 0.72f;
    if (ax <= knee) return x;
    float sign = (x >= 0.0f) ? 1.0f : -1.0f;
    float over = ax - knee;
    float span = lim - knee;
    return sign * (knee + span * (over / (over + span)));
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(tec_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float rng_signed(tec_inst_t* inst) {
    return rng01(inst) * 2.0f - 1.0f;
}

static inline float step_modal(tec_modal_res_t* m, float exc, float freq_hz, float inv_sr, float damping_r) {
    float f = clampf(freq_hz, 20.0f, 2400.0f);
    float w = TEC_TWO_PI * f * inv_sr;
    if (w > 1.25f) w = 1.25f;
    float r = clampf(damping_r, 0.75f, 0.972f);
    float a1 = -2.0f * r * cosf(w);
    float a2 = r * r;
    float gain = (1.0f - r) * 0.22f;
    float y = gain * exc - a1 * m->y1 - a2 * m->y2;
    if (!isfinite(y)) {
        m->y1 = 0.0f;
        m->y2 = 0.0f;
        return 0.0f;
    }
    m->y2 = m->y1;
    m->y1 = y;
    return y;
}

static inline void tec_trigger_quake(tec_inst_t* inst) {
    /* Seltene, aber tiefe und lange Ruptur mit anschließender langer Ruhephase */
    inst->quake_env = clampf(inst->quake_env + 0.55f + 0.35f * rng01(inst), 0.0f, 1.0f);
    inst->rupture_burst = clampf(0.45f + 0.45f * rng01(inst), 0.0f, 1.0f);
    inst->slip_vel = clampf(inst->slip_vel + 0.35f + 0.35f * rng01(inst), 0.0f, 1.0f);
    inst->stress = 0.02f + 0.08f * rng01(inst);
    inst->quiet_timer = 3.5f + 8.5f * rng01(inst);
}

static synaps_dsp_status_t tec_realloc_buffers(tec_inst_t* inst, double sr) {
    uint32_t elen = (uint32_t)(sr * (double)TEC_MAX_ECHO_SEC) + 128u;
    if (elen < 32768u) elen = 32768u;

    float* el = (float*)calloc((size_t)elen, sizeof(float));
    float* er = (float*)calloc((size_t)elen, sizeof(float));
    if (!el || !er) {
        free(el);
        free(er);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    free(inst->echo_l);
    free(inst->echo_r);
    inst->echo_l = el;
    inst->echo_r = er;
    inst->echo_len = elen;
    inst->echo_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void tec_reset_state(tec_inst_t* inst, uint64_t seed) {
    double sr = (inst && inst->sr > 1.0) ? inst->sr : 48000.0;
    synaps_adda_reset(&inst->adda_l, sr);
    synaps_adda_reset(&inst->adda_r, sr);
    inst->seed = (seed != 0ULL) ? seed : TEC_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->stress = 0.15f + 0.35f * rng01(inst);
    inst->slip_vel = 0.0f;
    inst->quake_env = 0.0f;
    inst->rupture_burst = 0.0f;
    inst->quiet_timer = 1.5f + 5.0f * rng01(inst);
    inst->rand_drift_rate = 0.5f + rng01(inst);
    inst->rand_mass_bias = rng_signed(inst);
    inst->rand_pan_bias = rng_signed(inst);

    inst->plate_ph    = wrap_two_pi(rng01(inst) * TEC_TWO_PI);
    inst->sub_ph      = wrap_two_pi(rng01(inst) * TEC_TWO_PI);
    inst->deep_sub_ph = wrap_two_pi(rng01(inst) * TEC_TWO_PI);
    inst->conv_a_ph   = wrap_two_pi(rng01(inst) * TEC_TWO_PI);
    inst->conv_b_ph   = wrap_two_pi(rng01(inst) * TEC_TWO_PI);
    inst->conv_c_ph   = wrap_two_pi(rng01(inst) * TEC_TWO_PI);
    inst->fault_ph    = wrap_two_pi(rng01(inst) * TEC_TWO_PI);

    memset(inst->modal_l, 0, sizeof(inst->modal_l));
    memset(inst->modal_r, 0, sizeof(inst->modal_r));

    inst->scree_bp_l = 0.0f;
    inst->scree_lp_l = 0.0f;
    inst->scree_bp_r = 0.0f;
    inst->scree_lp_r = 0.0f;
    inst->magma_lp_l = 0.0f;
    inst->magma_lp_r = 0.0f;

    inst->room_lp_l = 0.0f;
    inst->room_lp_r = 0.0f;
    inst->room_hp_l = 0.0f;
    inst->room_hp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->pdc_xl = inst->pdc_yl = inst->pdc_xr = inst->pdc_yr = 0.0f;
    inst->last_trig_high = 0;

    if (inst->echo_l && inst->echo_len > 0u) {
        memset(inst->echo_l, 0, (size_t)inst->echo_len * sizeof(float));
    }
    if (inst->echo_r && inst->echo_len > 0u) {
        memset(inst->echo_r, 0, (size_t)inst->echo_len * sizeof(float));
    }
    inst->echo_idx = 0u;
}

static synaps_dsp_status_t tec_create(double sample_rate,
                                    uint32_t max_block_size,
                                    synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    tec_inst_t* inst = (tec_inst_t*)calloc(1, sizeof(tec_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (tec_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        free(inst);
        return SYNAPS_DSP_ERR_ALLOC;
    }

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    tec_reset_state(inst, TEC_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void tec_destroy(synaps_dsp_instance_t* instance) {
    tec_inst_t* inst = (tec_inst_t*)instance;
    if (!inst) return;
    free(inst->echo_l);
    free(inst->echo_r);
    free(inst);
}

static synaps_dsp_status_t tec_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    tec_reset_state((tec_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t tec_set_sample_rate(synaps_dsp_instance_t* instance,
                                             double sample_rate,
                                             uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    tec_inst_t* inst = (tec_inst_t*)instance;
    if (tec_realloc_buffers(inst, sample_rate) != SYNAPS_DSP_OK) {
        return SYNAPS_DSP_ERR_ALLOC;
    }
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    tec_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void tec_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const tec_inst_t* inst = (const tec_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t tec_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t tec_get_param_info(const synaps_dsp_instance_t* instance,
                                            uint32_t index,
                                            synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t tec_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    tec_inst_t* inst = (tec_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float tec_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const tec_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t tec_process(synaps_dsp_instance_t* instance,
                                     const synaps_dsp_process_ctx_t* ctx) {
    if (ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f)) {
                const float _p = (_ev->data1 > 0 && _ev->data1 < 128) ? ((float)_ev->data1 / 127.0f) : 0.5f;
                tec_set_param(instance, 0u, _p);
            } else if (_ev->type == SYNAPS_DSP_EVENT_PITCH_CV) {
                tec_set_param(instance, 0u, _ev->value);
            } else if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0) {
                tec_set_param(instance, (uint32_t)_ev->data1, _ev->value);
            }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    tec_inst_t* inst = (tec_inst_t*)instance;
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

    uint32_t echo_len = inst->echo_len;
    float smooth_coeff = clampf(TEC_TWO_PI * 10.0f * inv_sr, 0.0003f, 0.08f);
    float dc_r = expf(-TEC_TWO_PI * 24.0f * inv_sr);

    /* Längere Abklingzeiten für große tektonische Massen und Räume */
    float quake_decay = expf(-inv_sr / 3.80f);
    float burst_decay = expf(-inv_sr / 0.55f);
    float slip_decay  = expf(-inv_sr / 0.90f);

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.5f, 1.5f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.5f, 1.5f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.5f, 1.5f) : 0.0f;

        int trig_high = (fabsf(cv2) > 0.85f || cv1 > 0.90f) ? 1 : 0;
        if (trig_high && !inst->last_trig_high) {
            tec_trigger_quake(inst);
        }
        inst->last_trig_high = trig_high;

        float drift_norm = clampf(inst->smooth[PARAM_DRIFT_RT] + cv0 * 0.25f, 0.0f, 1.0f);
        float plate_hz   = clampf(inst->smooth[PARAM_PLATE_HZ] * powf(2.0f, cv1 * 0.5f), 26.0f, 90.0f);
        float magma_norm = clampf(inst->smooth[PARAM_MAGMA_BL] + cv2 * 0.25f, 0.0f, 1.0f);
        float scree_hz   = clampf(inst->smooth[PARAM_SCREE_LP] * powf(2.0f, cv2 * 0.65f), 120.0f, 1400.0f);
        float space_norm = clampf(inst->smooth[PARAM_SPACE]    + cv3 * 0.25f, 0.0f, 1.0f);
        float stereo_w   = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_norm = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        if (level_norm <= 0.005f) level_norm = 0.0f;

        /* Zufällige Macro-Drift-Impulse & lange Ruhephasen */
        if (rng01(inst) < (0.000008f + 0.000025f * drift_norm)) {
            inst->rand_drift_rate = 0.35f + 1.15f * rng01(inst);
            inst->rand_mass_bias = clampf(inst->rand_mass_bias + rng_signed(inst) * 0.35f, -1.0f, 1.0f);
            inst->rand_pan_bias = clampf(inst->rand_pan_bias + rng_signed(inst) * 0.30f, -1.0f, 1.0f);
            if (rng01(inst) < 0.45f) {
                inst->quiet_timer += 2.0f + 7.0f * rng01(inst);
            }
        }

        if (inst->quiet_timer > 0.0f) {
            inst->quiet_timer -= inv_sr;
            if (inst->quiet_timer < 0.0f) inst->quiet_timer = 0.0f;
        }

        /* Sehr langsame, nicht-periodische Konvektions- und Plattenzellen */
        float eff_drift = drift_norm * inst->rand_drift_rate;
        inst->conv_a_ph = wrap_two_pi(inst->conv_a_ph + TEC_TWO_PI * (0.005f + 0.022f * eff_drift) * inv_sr);
        inst->conv_b_ph = wrap_two_pi(inst->conv_b_ph + TEC_TWO_PI * (0.009f + 0.036f * magma_norm) * inv_sr);
        inst->conv_c_ph = wrap_two_pi(inst->conv_c_ph + TEC_TWO_PI * (0.015f + 0.055f * eff_drift) * inv_sr);
        inst->fault_ph  = wrap_two_pi(inst->fault_ph  + TEC_TWO_PI * (0.003f + 0.014f * eff_drift) * inv_sr);

        float conv_a = sinf(inst->conv_a_ph);
        float conv_b = sinf(inst->conv_b_ph + 0.55f * conv_a);
        float conv_c = sinf(inst->conv_c_ph - 0.45f * conv_b);
        float conv_field = 0.52f * conv_a + 0.30f * conv_b + 0.18f * conv_c;

        /* Langsamer Spannungsaufbau, viel Ruhe, seltene Rupturen */
        float quiet_damp = (inst->quiet_timer > 0.0f) ? 0.25f : 1.0f;
        float stress_rate = (0.006f + eff_drift * 0.045f + 0.012f * conv_a) * quiet_damp;
        inst->stress = clampf(inst->stress + stress_rate * inv_sr, 0.0f, 1.10f);

        if (inst->stress >= 1.0f && inst->quiet_timer <= 0.0f) {
            tec_trigger_quake(inst);
        } else if (inst->stress > 0.78f && inst->quiet_timer <= 0.0f &&
                   rng01(inst) < (0.000004f + 0.000018f * eff_drift)) {
            /* Sehr seltener, tiefer Spannungs-Rutsch */
            inst->slip_vel = clampf(inst->slip_vel + 0.14f + 0.16f * rng01(inst), 0.0f, 1.0f);
            inst->rupture_burst = clampf(inst->rupture_burst + 0.22f * rng01(inst), 0.0f, 1.0f);
            inst->stress = clampf(inst->stress - 0.18f, 0.0f, 1.10f);
            inst->quiet_timer = 2.0f + 5.0f * rng01(inst);
        }

        inst->quake_env *= quake_decay;
        inst->rupture_burst *= burst_decay;
        inst->slip_vel *= slip_decay;
        if (fabsf(inst->quake_env) < 1e-12f) inst->quake_env = 0.0f;
        if (fabsf(inst->rupture_burst) < 1e-12f) inst->rupture_burst = 0.0f;
        if (fabsf(inst->slip_vel) < 1e-12f) inst->slip_vel = 0.0f;

        /* Große Objekte: tiefere Grundfrequenz, Sub- & Tief-Sub-Schichten */
        float mass_scale = clampf(0.62f + 0.14f * inst->rand_mass_bias - 0.12f * space_norm, 0.42f, 0.85f);
        float pitch_drift = 1.0f + 0.025f * conv_field + 0.035f * sinf(inst->fault_ph) + 0.045f * inst->slip_vel;
        float eff_plate_hz = clampf(plate_hz * mass_scale * pitch_drift, 18.0f, 75.0f);

        inst->plate_ph    = wrap_two_pi(inst->plate_ph    + TEC_TWO_PI * eff_plate_hz * inv_sr);
        inst->sub_ph      = wrap_two_pi(inst->sub_ph      + TEC_TWO_PI * (eff_plate_hz * 0.5f * (1.0f + 0.010f * conv_b)) * inv_sr);
        inst->deep_sub_ph = wrap_two_pi(inst->deep_sub_ph + TEC_TWO_PI * (eff_plate_hz * 0.25f * (1.0f + 0.006f * conv_c)) * inv_sr);

        /* Ruhiges, massives Fundament mit viel Raum für Stille/Atmung */
        float calm_scale = 0.68f + 0.32f * (0.5f + 0.5f * conv_a);
        float crust_core = (
            sinf(inst->plate_ph) * (0.20f + 0.14f * inst->stress) +
            sinf(inst->sub_ph) * (0.26f + 0.08f * magma_norm) +
            sinf(inst->deep_sub_ph) * 0.22f
        ) * calm_scale;

        /* Langsame Mantel-Konvektion mit Zufalls-Varianz */
        float magma_exc = (
            sinf(inst->conv_b_ph + 1.4f * conv_a) * 0.38f +
            rng_signed(inst) * (0.14f + 0.24f * magma_norm)
        ) * magma_norm * (0.30f + 0.70f * (0.5f + 0.5f * conv_c));

        float magma_alpha = clampf(TEC_TWO_PI * (14.0f + 42.0f * magma_norm) * inv_sr, 0.001f, 0.04f);
        inst->magma_lp_l += magma_alpha * (magma_exc * (0.5f + 0.22f * conv_a) - inst->magma_lp_l);
        inst->magma_lp_r += magma_alpha * (magma_exc * (0.5f - 0.22f * conv_a) - inst->magma_lp_r);

        /* Sehr zurückhaltendes, tief gefiltertes Geröll/Ruptur-Rauschen (wenig Ruption) */
        float scree_amt = inst->quake_env * 0.14f + inst->rupture_burst * 0.22f + inst->slip_vel * 0.10f;
        float scree_exc_l = rng_signed(inst) * scree_amt;
        float scree_exc_r = rng_signed(inst) * scree_amt;

        float eff_scree_hz = clampf(scree_hz * (0.35f + 0.45f * (0.5f + 0.5f * conv_b)), 70.0f, 900.0f);
        float bp_a = clampf(TEC_TWO_PI * clampf(eff_scree_hz * 1.3f, 90.0f, 1400.0f) * inv_sr, 0.004f, 0.35f);
        float lp_a = clampf(TEC_TWO_PI * eff_scree_hz * inv_sr, 0.003f, 0.30f);

        inst->scree_bp_l += bp_a * (scree_exc_l - inst->scree_bp_l);
        inst->scree_lp_l += lp_a * (inst->scree_bp_l - inst->scree_lp_l);
        inst->scree_bp_r += bp_a * (scree_exc_r - inst->scree_bp_r);
        inst->scree_lp_r += lp_a * (inst->scree_bp_r - inst->scree_lp_r);

        /* Träge Modalresonatoren für große Massen & Kavernen */
        float exc_l = crust_core * 0.58f + inst->magma_lp_l * 0.65f + inst->scree_lp_l * 0.32f;
        float exc_r = crust_core * 0.58f + inst->magma_lp_r * 0.65f + inst->scree_lp_r * 0.32f;

        float mod_sum_l = 0.0f;
        float mod_sum_r = 0.0f;
        static const float mod_weights[TEC_MODAL_CNT] = { 0.48f, 0.26f, 0.14f, 0.08f };
        for (uint32_t m = 0u; m < TEC_MODAL_CNT; ++m) {
            float f_m = eff_plate_hz * g_modal_ratios[m] * (1.0f + 0.008f * conv_field * (float)(m + 1u));
            float damp = 0.915f + 0.042f * (1.0f - eff_drift * 0.35f);
            mod_sum_l += step_modal(&inst->modal_l[m], exc_l * 0.38f, f_m, inv_sr, damp) * mod_weights[m];
            mod_sum_r += step_modal(&inst->modal_r[m], exc_r * 0.38f, f_m * 1.002f, inv_sr, damp) * mod_weights[m];
        }

        float pan_drift = clampf((0.35f * conv_b + 0.25f * inst->rand_pan_bias) * stereo_w, -0.75f, 0.75f);
        float dry_l = (exc_l * 0.62f + mod_sum_l * 0.85f) * (1.0f - 0.22f * pan_drift);
        float dry_r = (exc_r * 0.62f + mod_sum_r * 0.85f) * (1.0f + 0.22f * pan_drift);

        /* Langer, weicher, langsam driftender Raum ohne repetitives Echo-Pumpen */
        float mod_d1 = 0.025f * sinf(inst->conv_a_ph + inst->fault_ph) * space_norm;
        float mod_d2 = 0.030f * cosf(inst->conv_b_ph - inst->fault_ph) * space_norm;
        uint32_t tap_l = (uint32_t)clampf((float)sr * (0.28f + 0.55f * space_norm + mod_d1), 128.0f, (float)(echo_len - 16u));
        uint32_t tap_r = (uint32_t)clampf((float)sr * (0.41f + 0.68f * space_norm + mod_d2), 128.0f, (float)(echo_len - 16u));

        float d_l = inst->echo_l[(inst->echo_idx + echo_len - tap_l) % echo_len];
        float d_r = inst->echo_r[(inst->echo_idx + echo_len - tap_r) % echo_len];

        float damp_a = clampf(TEC_TWO_PI * (140.0f + 260.0f * (1.0f - space_norm * 0.5f)) * inv_sr, 0.004f, 0.18f);
        inst->room_lp_l += damp_a * (d_l - inst->room_lp_l);
        inst->room_lp_r += damp_a * (d_r - inst->room_lp_r);

        float fb = clampf(0.32f + 0.42f * space_norm, 0.08f, 0.72f);
        inst->echo_l[inst->echo_idx] = soft_clip(dry_l * 0.38f + inst->room_lp_r * fb, 0.72f);
        inst->echo_r[inst->echo_idx] = soft_clip(dry_r * 0.38f + inst->room_lp_l * fb, 0.72f);
        inst->echo_idx = (inst->echo_idx + 1u) % echo_len;

        float wet = clampf(0.24f + 0.46f * space_norm, 0.0f, 0.68f);
        float dry = 1.0f - 0.16f * wet;
        float mix_l = dry_l * dry + inst->room_lp_l * wet;
        float mix_r = dry_r * dry + inst->room_lp_r * wet;

        float out_gain = (level_norm <= 0.01f) ? 0.0f : (powf(level_norm, 0.72f) * 1.95f);
        float pre_l = soft_clip(mix_l * out_gain, 0.86f);
        float pre_r = soft_clip(mix_r * out_gain, 0.86f);
        float dc_l = pre_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = pre_l; inst->dc_y_l = dc_l;
        float dc_r_val = pre_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = pre_r; inst->dc_y_r = dc_r_val;
        out_l[i] = soft_clip(dc_l, 0.86f);
        out_r[i] = soft_clip(dc_r_val, 0.86f);
    }

        {
        tec_inst_t* inst = (tec_inst_t*)instance;
        synaps_adda_cfg_t cfg = { 1.0f, 20.0f, 0.0f, 1.0f };
        double sr = (ctx->sample_rate > 1.0) ? ctx->sample_rate : ((inst->sr > 1.0) ? inst->sr : 48000.0);
        if (inst->adda_l.sr <= 1.0) synaps_adda_reset(&inst->adda_l, sr);
        if (inst->adda_r.sr <= 1.0) synaps_adda_reset(&inst->adda_r, sr);
        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            out_l[i] = synaps_adda_process_sample(&inst->adda_l, &cfg, out_l[i], 1.0f);
            out_r[i] = synaps_adda_process_sample(&inst->adda_r, &cfg, out_r[i], 1.0f);
            /* synaps_post_dc2 (eigener State, damit Pre- und Post-ADDA sich nicht gegenseitig zerlegen) */
            {
                float dc2_r = expf(-TEC_TWO_PI * 40.0f * inv_sr);
                float d2l = out_l[i] - inst->pdc_xl + dc2_r * inst->pdc_yl;
                inst->pdc_xl = out_l[i]; inst->pdc_yl = d2l;
                float d2r = out_r[i] - inst->pdc_xr + dc2_r * inst->pdc_yr;
                inst->pdc_xr = out_r[i]; inst->pdc_yr = d2r;
                float tl = soft_clip(d2l * 1.45f, 0.92f);
                float tr = soft_clip(d2r * 1.45f, 0.92f);
                static float prev_tl = 0.0f, prev_tr = 0.0f;
                const float max_slew = 0.18f;
                tl = prev_tl + clampf(tl - prev_tl, -max_slew, max_slew);
                tr = prev_tr + clampf(tr - prev_tr, -max_slew, max_slew);
                prev_tl = tl;
                prev_tr = tr;
                out_l[i] = clampf(tl, -0.98f, 0.98f);
                out_r[i] = clampf(tr, -0.98f, 0.98f);
            }
        }
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_tec_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    tec_create,
    tec_destroy,
    tec_reset,
    tec_set_sample_rate,
    tec_get_io_spec,
    tec_get_param_count,
    tec_get_param_info,
    tec_set_param,
    tec_get_param,
    tec_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_tec_api;
}
