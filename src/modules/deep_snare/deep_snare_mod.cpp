#include "synaps_dsp.h"

#include "synaps_dsp_core.hpp"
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
#define DS_DELAY_MAX    14000u

typedef enum ds_param_idx {
    PARAM_NOTE = 0,
    PARAM_DECAY,
    PARAM_SNAP,
    PARAM_NOISE,
    PARAM_TONE,
    PARAM_METAL,
    PARAM_DUB_TAIL,
    PARAM_STEREO,
    PARAM_DRIVE,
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
    int external_events_seen;
    int last_trig_high;

    double step_phase;
    double shell_phase_l;
    double shell_phase_r;
    double ring_phase;

    float env;
    float pitch_env;
    float snap_env;
    float declick_env;

    float noise_lp_l;
    float noise_lp_r;
    float bp_low_l;
    float bp_band_l;
    float bp_low_r;
    float bp_band_r;

    float dly_l[DS_DELAY_MAX];
    float dly_r[DS_DELAY_MAX];
    uint32_t dly_idx;
    float dly_pos_l;
    float dly_pos_r;
    float dly_lp_l;
    float dly_lp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
    float out_lp_l;
    float out_lp_r;
    float last_out_l;
    float last_out_r;
    synaps::dsp::DcBlocker dc_l;
    synaps::dsp::DcBlocker dc_r;
} ds_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "note",     "Note",     "midi", "core",   0.0f, 127.0f, 52.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "decay",    "Decay",    "",     "env",    0.0f,   1.0f, 0.28f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "snap",     "Snap",     "",     "body",   0.0f,   1.0f, 0.56f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "noise",    "Noise",    "",     "wires",  0.0f,   1.0f, 0.62f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "tone",     "Tone",     "",     "filter", 0.0f,   1.0f, 0.48f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "metal",    "Metal",    "",     "rim",    0.0f,   1.0f, 0.46f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "dub_tail", "Dub Tail", "",     "dub",    0.0f,   1.0f, 0.36f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "stereo",   "Stereo",   "",     "space",  0.0f,   1.0f, 0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "drive",    "Drive",    "",     "sat",    0.0f,   1.0f, 0.32f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 9u, "level",    "Level",    "",     "out",    0.0f,   1.5f, 0.85f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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
    float g = 1.0f + d * 3.4f;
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

static inline float rng_unit(ds_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return ((float)((r >> 40) & 0x00ffffffULL) / 8388608.0f) - 1.0f;
}

static void ds_retrigger(ds_inst_t* inst, float vel) {
    float v = clampf(vel, 0.15f, 1.0f);
    inst->velocity = v;
    inst->env = 0.85f + 0.15f * v;
    inst->pitch_env = 0.80f + 0.20f * v;
    inst->snap_env = 0.35f + 0.35f * v;
    inst->declick_env = 0.01f;
    inst->noise_lp_l *= 0.35f;
    inst->noise_lp_r *= 0.35f;
    inst->bp_band_l *= 0.35f;
    inst->bp_band_r *= 0.35f;
    inst->dly_lp_l *= 0.50f;
    inst->dly_lp_r *= 0.50f;
    inst->shell_phase_l = 0.0;
    inst->shell_phase_r = (0.03 * (double)inst->params[PARAM_STEREO]);
    inst->ring_phase = 0.0;
    inst->out_lp_l *= 0.25f;
    inst->out_lp_r *= 0.25f;
}

static void ds_reset_state(ds_inst_t* inst, uint64_t seed) {
    inst->dc_l.set_cutoff_hz(20.0f, inst->sr > 0.0 ? inst->sr : 48000.0);
    inst->dc_r.set_cutoff_hz(20.0f, inst->sr > 0.0 ? inst->sr : 48000.0);
    inst->dc_l.reset();
    inst->dc_r.reset();
    inst->seed = (seed != 0ULL) ? seed : DS_DEFAULT_SEED;
    inst->rng_state = inst->seed;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->pitch_cv = 0.0f;
    inst->velocity = 0.88f;
    inst->gate_high = 0;
    inst->external_events_seen = 0;
    inst->last_trig_high = 0;

    inst->step_phase = 0.0;
    inst->shell_phase_l = 0.0;
    inst->shell_phase_r = 0.0;
    inst->ring_phase = 0.0;

    inst->env = 0.0f;
    inst->pitch_env = 0.0f;
    inst->snap_env = 0.0f;

    inst->noise_lp_l = 0.0f;
    inst->noise_lp_r = 0.0f;
    inst->bp_low_l = 0.0f;
    inst->bp_band_l = 0.0f;
    inst->bp_low_r = 0.0f;
    inst->bp_band_r = 0.0f;

    memset(inst->dly_l, 0, sizeof(inst->dly_l));
    memset(inst->dly_r, 0, sizeof(inst->dly_r));
    inst->dly_idx = 0u;
    inst->dly_pos_l = 0.0f;
    inst->dly_pos_r = 0.0f;
    inst->dly_lp_l = 0.0f;
    inst->dly_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;
    inst->out_lp_l = 0.0f;
    inst->out_lp_r = 0.0f;
    inst->last_out_l = 0.0f;
    inst->last_out_r = 0.0f;

    ds_retrigger(inst, 0.88f);
}

static void ds_handle_events(ds_inst_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!ctx || !ctx->events || ctx->num_events == 0u) return;
    inst->external_events_seen = 1;
    for (uint32_t i = 0u; i < ctx->num_events; ++i) {
        const synaps_dsp_event_t* ev = &ctx->events[i];
        switch (ev->type) {
            case SYNAPS_DSP_EVENT_NOTE_ON:
                if (ev->data2 > 0) {
                    inst->params[PARAM_NOTE] = clampf((float)ev->data1, 0.0f, 127.0f);
                    inst->gate_high = 1;
                    ds_retrigger(inst, (float)ev->data2 / 127.0f);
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
                    ds_retrigger(inst, (ev->value > 0.0f) ? ev->value : 0.88f);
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
    synaps::dsp::ScopedFtzdaz ftzdaz_guard;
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

    float smooth_coeff = clampf(DS_TWO_PI * 28.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-DS_TWO_PI * 18.0f * inv_sr);

    uint32_t dly_len_l = (uint32_t)(sr * 0.165);
    uint32_t dly_len_r = (uint32_t)(sr * 0.215);
    if (dly_len_l < 64u) dly_len_l = 64u;
    if (dly_len_r < 64u) dly_len_r = 64u;
    if (dly_len_l >= DS_DELAY_MAX) dly_len_l = DS_DELAY_MAX - 1u;
    if (dly_len_r >= DS_DELAY_MAX) dly_len_r = DS_DELAY_MAX - 1u;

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
            ds_retrigger(inst, 0.90f);
        }
        inst->last_trig_high = trig_high;

        float note      = clampf(inst->smooth[PARAM_NOTE] + inst->pitch_cv + cv0 * 12.0f, 32.0f, 84.0f);
        float decay_n   = clampf(inst->smooth[PARAM_DECAY] + cv1 * 0.25f, 0.0f, 1.0f);
        float snap      = clampf(inst->smooth[PARAM_SNAP] + cv2 * 0.25f, 0.0f, 1.0f);
        float noise_mix = clampf(inst->smooth[PARAM_NOISE] + cv3 * 0.25f, 0.0f, 1.0f);
        float tone_n    = clampf(inst->smooth[PARAM_TONE], 0.0f, 1.0f);
        float metal     = clampf(inst->smooth[PARAM_METAL], 0.0f, 1.0f);
        float dub_tail  = clampf(inst->smooth[PARAM_DUB_TAIL], 0.0f, 1.0f);
        float stereo    = clampf(inst->smooth[PARAM_STEREO], 0.0f, 1.0f);
        float drive     = clampf(inst->smooth[PARAM_DRIVE], 0.0f, 1.0f);
        float level     = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.5f);

        if (level <= 0.005f) {
            out_l[i] = 0.0f;
            if (out_r) out_r[i] = 0.0f;
            continue;
        }

        /* Im Test-/Standalone-Modus ohne externe Events: dunkler Deep-Techno-Backbeat/Ghost-Groove */
        if (!inst->external_events_seen) {
            double groove_hz = 2.65;
            inst->step_phase += groove_hz / sr;
            if (inst->step_phase >= 1.0) {
                inst->step_phase -= floor(inst->step_phase);
                ds_retrigger(inst, 0.88f);
            }
        }

        float base_hz = clampf(midi_to_hz(note), 95.0f, 1400.0f);

        float tau_s       = 0.045f + powf(decay_n, 1.75f) * 0.55f;
        float pitch_tau_s = 0.012f + snap * 0.024f;
        float snap_tau_s  = 0.0045f + (1.0f - tone_n) * 0.0055f;

        float env_coeff   = expf(-1.0f / (tau_s * (float)sr));
        float pitch_coeff = expf(-1.0f / (pitch_tau_s * (float)sr));
        float snap_coeff  = expf(-1.0f / (snap_tau_s * (float)sr));
        float declick_coeff = 1.0f - expf(-1.0f / (0.008f * (float)sr));
        inst->declick_env += declick_coeff * (1.0f - inst->declick_env);

        float f_shell = clampf(base_hz * (1.0f + powf(inst->pitch_env, 1.3f) * (0.65f + 1.55f * snap)), 75.0f, 3600.0f);
        inst->shell_phase_l = wrap_unit_d(inst->shell_phase_l + (double)(f_shell * (1.0f - 0.004f * stereo)) / sr);
        inst->shell_phase_r = wrap_unit_d(inst->shell_phase_r + (double)(f_shell * (1.0f + 0.004f * stereo)) / sr);

        float f_ring = clampf(base_hz * (2.42f + metal * 1.65f), 180.0f, 7500.0f);
        inst->ring_phase = wrap_unit_d(inst->ring_phase + (double)f_ring / sr);
        float ring_sig = sinf((float)(inst->ring_phase * DS_TWO_PI));

        float shell_l = sinf((float)(inst->shell_phase_l * DS_TWO_PI)) + ring_sig * (0.28f * metal);
        float shell_r = sinf((float)(inst->shell_phase_r * DS_TWO_PI)) - ring_sig * (0.28f * metal);

        float n_l = rng_unit(inst);
        float n_r = rng_unit(inst);
        float n_lp_a = clampf(DS_TWO_PI * (2200.0f + tone_n * 6800.0f) * inv_sr, 0.04f, 0.94f);
        inst->noise_lp_l += n_lp_a * (n_l - inst->noise_lp_l);
        inst->noise_lp_r += n_lp_a * (n_r - inst->noise_lp_r);

        float bp_freq = clampf(520.0f + tone_n * 2100.0f + inst->snap_env * 900.0f, 240.0f, 6500.0f);
        float f_svf = clampf(2.0f * sinf((float)M_PI * bp_freq * inv_sr), 0.01f, 1.25f);
        float q_damp = clampf(0.82f - metal * 0.42f, 0.25f, 0.92f);

        float exc_gate = 0.25f + 0.75f * inst->declick_env;
        float wire_exc_l = (inst->noise_lp_l * (0.75f + 0.45f * noise_mix) + ring_sig * (0.35f * metal) + inst->snap_env * (0.28f * snap)) * exc_gate;
        float wire_exc_r = (inst->noise_lp_r * (0.75f + 0.45f * noise_mix) - ring_sig * (0.35f * metal) + inst->snap_env * (0.28f * snap)) * exc_gate;

        inst->bp_low_l += f_svf * inst->bp_band_l;
        float bp_out_l = inst->bp_band_l;
        inst->bp_band_l += f_svf * (wire_exc_l - inst->bp_low_l - q_damp * inst->bp_band_l);

        inst->bp_low_r += f_svf * inst->bp_band_r;
        float bp_out_r = inst->bp_band_r;
        inst->bp_band_r += f_svf * (wire_exc_r - inst->bp_low_r - q_damp * inst->bp_band_r);

        float body_mix = clampf(1.0f - noise_mix * 0.65f, 0.25f, 1.0f);
        float dc_sq = inst->declick_env * inst->declick_env;
        float dc_cube = dc_sq * inst->declick_env;
        float snap_gated = inst->snap_env * dc_cube;
        float dry_l = (shell_l * body_mix * 0.62f + bp_out_l * (0.28f + 0.72f * noise_mix) + snap_gated * 0.14f * snap) * inst->env * dc_cube;
        float dry_r = (shell_r * body_mix * 0.62f + bp_out_r * (0.28f + 0.72f * noise_mix) + snap_gated * 0.14f * snap) * inst->env * dc_cube;

        /* Dunkler Dub-Delay/Room-Schwanz für tiefe Räume */
        float dly_a = 1.0f - expf(-1.0f / (0.010f * (float)sr));
        if (inst->dly_pos_l <= 0.0f) inst->dly_pos_l = (float)dly_len_l;
        if (inst->dly_pos_r <= 0.0f) inst->dly_pos_r = (float)dly_len_r;
        inst->dly_pos_l += dly_a * ((float)dly_len_l - inst->dly_pos_l);
        inst->dly_pos_r += dly_a * ((float)dly_len_r - inst->dly_pos_r);
        uint32_t dl_l = (uint32_t)clampf(inst->dly_pos_l, 1.0f, (float)(DS_DELAY_MAX - 2u));
        uint32_t dl_r = (uint32_t)clampf(inst->dly_pos_r, 1.0f, (float)(DS_DELAY_MAX - 2u));
        uint32_t r_idx_l = (inst->dly_idx + DS_DELAY_MAX - dl_l) % DS_DELAY_MAX;
        uint32_t r_idx_r = (inst->dly_idx + DS_DELAY_MAX - dl_r) % DS_DELAY_MAX;
        float tap_l = inst->dly_l[r_idx_l];
        float tap_r = inst->dly_r[r_idx_r];

        float fb_amt = 0.16f + 0.40f * dub_tail;
        float dly_lp_a = clampf(DS_TWO_PI * (850.0f + tone_n * 2200.0f) * inv_sr, 0.01f, 0.60f);
        inst->dly_lp_l += dly_lp_a * ((dry_l * (0.30f + 0.70f * dub_tail) + tap_r * fb_amt) - inst->dly_lp_l);
        inst->dly_lp_r += dly_lp_a * ((dry_r * (0.30f + 0.70f * dub_tail) + tap_l * fb_amt) - inst->dly_lp_r);

        inst->dly_l[inst->dly_idx] = soft_sat(inst->dly_lp_l, 0.22f);
        inst->dly_r[inst->dly_idx] = soft_sat(inst->dly_lp_r, 0.22f);
        inst->dly_idx = (inst->dly_idx + 1u) % DS_DELAY_MAX;

        float mix_l = dry_l + tap_l * (0.10f + 0.48f * dub_tail);
        float mix_r = dry_r + tap_r * (0.10f + 0.48f * dub_tail);

        float mono_mid = 0.5f * (mix_l + mix_r);
        float side_diff = 0.5f * (mix_l - mix_r) * (0.25f + 1.15f * stereo);
        float st_l = mono_mid + side_diff;
        float st_r = mono_mid - side_diff;

        float sat_l = soft_sat(st_l, drive);
        float sat_r = soft_sat(st_r, drive);

        float dc_l = sat_l - inst->dc_x_l + dc_r * inst->dc_y_l;
        inst->dc_x_l = sat_l;
        inst->dc_y_l = dc_l;

        float dc_r_val = sat_r - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_r = sat_r;
        inst->dc_y_r = dc_r_val;

        float norm_lvl = clampf(level / 1.5f, 0.0f, 1.0f);
        float out_gain = (norm_lvl <= 0.01f) ? 0.0f : (powf(norm_lvl, 0.72f) * inst->velocity * 1.95f);

        inst->declick_env += declick_coeff * (1.0f - inst->declick_env);
        float dc_smooth = inst->declick_env * inst->declick_env;
        float target_l = soft_limit(dc_l * out_gain, 0.72f) * dc_smooth;
        float target_r = soft_limit(dc_r_val * out_gain, 0.72f) * dc_smooth;

        float out_a = clampf(DS_TWO_PI * 4800.0f * inv_sr, 0.08f, 0.75f);
        inst->out_lp_l += out_a * (target_l - inst->out_lp_l);
        inst->out_lp_r += out_a * (target_r - inst->out_lp_r);

        float max_step = 0.075f;
        float prev_l = (i > 0u) ? out_l[i - 1u] : inst->last_out_l;
        float prev_r = (out_r && i > 0u) ? out_r[i - 1u] : inst->last_out_r;
        float y_l = clampf(inst->out_lp_l, prev_l - max_step, prev_l + max_step);
        float y_r = clampf(inst->out_lp_r, prev_r - max_step, prev_r + max_step);

        out_l[i] = y_l;
        inst->last_out_l = y_l;
        if (out_r) {
            out_r[i] = y_r;
            inst->last_out_r = y_r;
        }
        inst->env       *= env_coeff;
        inst->pitch_env *= pitch_coeff;
        inst->snap_env  *= snap_coeff;
    }

        if (ctx->audio_out[0]) {
        for (uint32_t n = 0; n < ctx->num_frames; ++n) {
            ctx->audio_out[0][n] = inst->dc_l.process(ctx->audio_out[0][n]);
        }
    }
    if (ctx->audio_out[1]) {
        for (uint32_t n = 0; n < ctx->num_frames; ++n) {
            ctx->audio_out[1][n] = inst->dc_r.process(ctx->audio_out[1][n]);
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
