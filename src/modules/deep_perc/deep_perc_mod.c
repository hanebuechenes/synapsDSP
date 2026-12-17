#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DP_TWO_PI       6.28318530717958647692f
#define DP_DEFAULT_SEED 1337ULL
#define DP_DELAY_MAX    12000u

typedef enum dp_param_idx {
    PARAM_NOTE = 0,
    PARAM_DECAY,
    PARAM_FM_AMT,
    PARAM_RESO,
    PARAM_FREQ_HZ,
    PARAM_NOISE,
    PARAM_DUB_TAIL,
    PARAM_STEREO,
    PARAM_DRIVE,
    PARAM_LEVEL,
    PARAM_COUNT
} dp_param_idx_t;

typedef struct dp_inst {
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
    double car_phase_l;
    double car_phase_r;
    double mod_phase;

    float env;
    float sweep_env;
    float click_env;

    float bp_low_l;
    float bp_band_l;
    float bp_low_r;
    float bp_band_r;

    float dly_l[DP_DELAY_MAX];
    float dly_r[DP_DELAY_MAX];
    uint32_t dly_idx;
    float dly_lp_l;
    float dly_lp_r;

    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} dp_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "note",     "Note",     "midi", "core",   0.0f, 127.0f, 60.0f, 1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "decay",    "Decay",    "",     "env",    0.0f,   1.0f, 0.24f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "fm_amt",   "FM Amt",   "",     "fm",     0.0f,   1.0f, 0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "reso",     "Reso",     "",     "filter", 0.0f,   1.0f, 0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "freq_hz",  "Freq Hz",  "",     "filter", 0.0f,   1.0f, 0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "noise",    "Noise",    "",     "exc",    0.0f,   1.0f, 0.36f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "dub_tail", "Dub Tail", "",     "dub",    0.0f,   1.0f, 0.32f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "stereo",   "Stereo",   "",     "space",  0.0f,   1.0f, 0.30f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "drive",    "Drive",    "",     "sat",    0.0f,   1.0f, 0.30f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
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

static inline float rng_unit(dp_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return ((float)((r >> 40) & 0x00ffffffULL) / 8388608.0f) - 1.0f;
}

static void dp_retrigger(dp_inst_t* inst, float vel) {
    inst->velocity = clampf(vel, 0.15f, 1.0f);
    inst->env = 1.0f;
    inst->sweep_env = 1.0f;
    inst->click_env = 1.0f;
    inst->car_phase_l = 0.0;
    inst->car_phase_r = (0.04 * (double)inst->params[PARAM_STEREO]);
    inst->mod_phase = 0.0;
}

static void dp_reset_state(dp_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : DP_DEFAULT_SEED;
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
    inst->car_phase_l = 0.0;
    inst->car_phase_r = 0.0;
    inst->mod_phase = 0.0;

    inst->env = 0.0f;
    inst->sweep_env = 0.0f;
    inst->click_env = 0.0f;

    inst->bp_low_l = 0.0f;
    inst->bp_band_l = 0.0f;
    inst->bp_low_r = 0.0f;
    inst->bp_band_r = 0.0f;

    memset(inst->dly_l, 0, sizeof(inst->dly_l));
    memset(inst->dly_r, 0, sizeof(inst->dly_r));
    inst->dly_idx = 0u;
    inst->dly_lp_l = 0.0f;
    inst->dly_lp_r = 0.0f;

    inst->dc_x_l = 0.0f;
    inst->dc_x_r = 0.0f;
    inst->dc_y_l = 0.0f;
    inst->dc_y_r = 0.0f;

    dp_retrigger(inst, 0.88f);
}

static void dp_handle_events(dp_inst_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!ctx || !ctx->events || ctx->num_events == 0u) return;
    inst->external_events_seen = 1;
    for (uint32_t i = 0u; i < ctx->num_events; ++i) {
        const synaps_dsp_event_t* ev = &ctx->events[i];
        switch (ev->type) {
            case SYNAPS_DSP_EVENT_NOTE_ON:
                if (ev->data2 > 0) {
                    inst->params[PARAM_NOTE] = clampf((float)ev->data1, 0.0f, 127.0f);
                    inst->gate_high = 1;
                    dp_retrigger(inst, (float)ev->data2 / 127.0f);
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
                    dp_retrigger(inst, (ev->value > 0.0f) ? ev->value : 0.88f);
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

static synaps_dsp_status_t dp_create(double sample_rate,
                                   uint32_t max_block_size,
                                   synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dp_inst_t* inst = (dp_inst_t*)calloc(1u, sizeof(dp_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;

    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    dp_reset_state(inst, DP_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void dp_destroy(synaps_dsp_instance_t* instance) {
    free(instance);
}

static synaps_dsp_status_t dp_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    dp_reset_state((dp_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dp_set_sample_rate(synaps_dsp_instance_t* instance,
                                            double sample_rate,
                                            uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dp_inst_t* inst = (dp_inst_t*)instance;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    dp_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void dp_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const dp_inst_t* inst = (const dp_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 4096u;
}

static uint32_t dp_get_param_count(const synaps_dsp_instance_t* instance) {
    (void)instance;
    return PARAM_COUNT;
}

static synaps_dsp_status_t dp_get_param_info(const synaps_dsp_instance_t* instance,
                                           uint32_t index,
                                           synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t dp_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    dp_inst_t* inst = (dp_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float dp_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const dp_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t dp_process(synaps_dsp_instance_t* instance,
                                    const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || ctx->num_frames == 0u) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
    dp_inst_t* inst = (dp_inst_t*)instance;
    dp_handle_events(inst, ctx);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float smooth_coeff = clampf(DP_TWO_PI * 28.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-DP_TWO_PI * 16.0f * inv_sr);

    uint32_t dly_len_l = (uint32_t)(sr * 0.145);
    uint32_t dly_len_r = (uint32_t)(sr * 0.185);
    if (dly_len_l < 64u) dly_len_l = 64u;
    if (dly_len_r < 64u) dly_len_r = 64u;
    if (dly_len_l >= DP_DELAY_MAX) dly_len_l = DP_DELAY_MAX - 1u;
    if (dly_len_r >= DP_DELAY_MAX) dly_len_r = DP_DELAY_MAX - 1u;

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
            dp_retrigger(inst, 0.92f);
        }
        inst->last_trig_high = trig_high;

        float note      = clampf(inst->smooth[PARAM_NOTE] + inst->pitch_cv + cv0 * 12.0f, 36.0f, 96.0f);
        float decay_n   = clampf(inst->smooth[PARAM_DECAY] + cv1 * 0.25f, 0.0f, 1.0f);
        float fm_amt    = clampf(inst->smooth[PARAM_FM_AMT] + cv2 * 0.25f, 0.0f, 1.0f);
        float reso      = clampf(inst->smooth[PARAM_RESO] + cv3 * 0.25f, 0.0f, 1.0f);
        float freq_n    = clampf(inst->smooth[PARAM_FREQ_HZ], 0.0f, 1.0f);
        float noise_mix = clampf(inst->smooth[PARAM_NOISE], 0.0f, 1.0f);
        float dub_tail  = clampf(inst->smooth[PARAM_DUB_TAIL], 0.0f, 1.0f);
        float stereo    = clampf(inst->smooth[PARAM_STEREO], 0.0f, 1.0f);
        float drive     = clampf(inst->smooth[PARAM_DRIVE], 0.0f, 1.0f);
        float level     = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.5f);

        if (level <= 0.005f) {
            out_l[i] = 0.0f;
            if (out_r) out_r[i] = 0.0f;
            continue;
        }

        /* Im Test-/Standalone-Modus ohne externe Events: synkopierter Deep-Techno-Perc-Groove */
        if (!inst->external_events_seen) {
            double groove_hz = 4.20;
            inst->step_phase += groove_hz / sr;
            if (inst->step_phase >= 1.0) {
                inst->step_phase -= floor(inst->step_phase);
                dp_retrigger(inst, 0.88f);
            }
        }

        float base_hz = clampf(midi_to_hz(note), 110.0f, 2400.0f);

        float tau_s       = 0.025f + powf(decay_n, 1.75f) * 0.45f;
        float sweep_tau_s = 0.006f + powf(decay_n, 1.35f) * 0.032f;
        float click_tau_s = 0.0015f + (1.0f - freq_n) * 0.0045f;

        float env_coeff   = expf(-1.0f / (tau_s * (float)sr));
        float sweep_coeff = expf(-1.0f / (sweep_tau_s * (float)sr));
        float click_coeff = expf(-1.0f / (click_tau_s * (float)sr));

        float mod_ratio = 1.41421356f + fm_amt * 2.25f;
        float mod_hz = clampf(base_hz * mod_ratio, 120.0f, 7000.0f);
        inst->mod_phase = wrap_unit_d(inst->mod_phase + (double)mod_hz / sr);
        float mod_sig = sinf((float)(inst->mod_phase * DP_TWO_PI));

        float fm_dev = fm_amt * 5.2f * powf(inst->sweep_env, 1.35f);
        float f_cur_l = clampf(base_hz * (1.0f + inst->sweep_env * 1.4f + mod_sig * fm_dev * (1.0f - 0.12f * stereo)), 80.0f, 6500.0f);
        float f_cur_r = clampf(base_hz * (1.0f + inst->sweep_env * 1.4f + mod_sig * fm_dev * (1.0f + 0.12f * stereo)), 80.0f, 6500.0f);

        inst->car_phase_l = wrap_unit_d(inst->car_phase_l + (double)f_cur_l / sr);
        inst->car_phase_r = wrap_unit_d(inst->car_phase_r + (double)f_cur_r / sr);

        float osc_l = sinf((float)(inst->car_phase_l * DP_TWO_PI));
        float osc_r = sinf((float)(inst->car_phase_r * DP_TWO_PI));

        float n_l = rng_unit(inst);
        float n_r = rng_unit(inst);

        float bp_freq = clampf(base_hz * (0.45f + freq_n * 3.2f) + inst->sweep_env * 650.0f, 140.0f, 7500.0f);
        float f_svf = clampf(2.0f * sinf((float)M_PI * bp_freq * inv_sr), 0.01f, 1.25f);
        float q_damp = clampf(1.0f - reso * 0.86f, 0.08f, 0.92f);

        float exc_l = osc_l * (1.0f - noise_mix * 0.55f) + n_l * (noise_mix * 0.85f) + inst->click_env * 0.45f;
        float exc_r = osc_r * (1.0f - noise_mix * 0.55f) + n_r * (noise_mix * 0.85f) + inst->click_env * 0.45f;

        inst->bp_low_l += f_svf * inst->bp_band_l;
        float high_l = exc_l - inst->bp_low_l - q_damp * inst->bp_band_l;
        inst->bp_band_l += f_svf * high_l;

        inst->bp_low_r += f_svf * inst->bp_band_r;
        float high_r = exc_r - inst->bp_low_r - q_damp * inst->bp_band_r;
        inst->bp_band_r += f_svf * high_r;

        float dry_l = (inst->bp_band_l * (0.55f + 0.45f * reso) + osc_l * (0.42f - 0.22f * noise_mix)) * inst->env;
        float dry_r = (inst->bp_band_r * (0.55f + 0.45f * reso) + osc_r * (0.42f - 0.22f * noise_mix)) * inst->env;

        /* Dubbiger, dunkler Delay-Tail für typische Deep-Techno-Percussion */
        uint32_t r_idx_l = (inst->dly_idx + DP_DELAY_MAX - dly_len_l) % DP_DELAY_MAX;
        uint32_t r_idx_r = (inst->dly_idx + DP_DELAY_MAX - dly_len_r) % DP_DELAY_MAX;
        float tap_l = inst->dly_l[r_idx_l];
        float tap_r = inst->dly_r[r_idx_r];

        float fb_amt = 0.18f + 0.42f * dub_tail;
        float dly_lp_a = clampf(DP_TWO_PI * (900.0f + freq_n * 2400.0f) * inv_sr, 0.01f, 0.65f);
        inst->dly_lp_l += dly_lp_a * ((dry_l * (0.35f + 0.65f * dub_tail) + tap_r * fb_amt) - inst->dly_lp_l);
        inst->dly_lp_r += dly_lp_a * ((dry_r * (0.35f + 0.65f * dub_tail) + tap_l * fb_amt) - inst->dly_lp_r);

        inst->dly_l[inst->dly_idx] = soft_sat(inst->dly_lp_l, 0.25f);
        inst->dly_r[inst->dly_idx] = soft_sat(inst->dly_lp_r, 0.25f);
        inst->dly_idx = (inst->dly_idx + 1u) % DP_DELAY_MAX;

        float mix_l = dry_l + tap_l * (0.12f + 0.52f * dub_tail);
        float mix_r = dry_r + tap_r * (0.12f + 0.52f * dub_tail);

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

        out_l[i] = soft_limit(dc_l * out_gain, 0.88f);
        if (out_r) {
            out_r[i] = soft_limit(dc_r_val * out_gain, 0.88f);
        }

        inst->env       *= env_coeff;
        inst->sweep_env *= sweep_coeff;
        inst->click_env *= click_coeff;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_dp_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    dp_create,
    dp_destroy,
    dp_reset,
    dp_set_sample_rate,
    dp_get_io_spec,
    dp_get_param_count,
    dp_get_param_info,
    dp_set_param,
    dp_get_param,
    dp_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_dp_api;
}
