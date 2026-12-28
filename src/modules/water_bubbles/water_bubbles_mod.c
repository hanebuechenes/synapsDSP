#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef WB_TWO_PI
#define WB_TWO_PI 6.28318530717958647692f
#endif

#define WB_VOICES 48u
#define WB_TANK_SEC 4.5f
#define WB_AP_TAPS 4u

typedef enum wb_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_MODE,
    PARAM_MORPH,
    PARAM_BUBBLE_DENSITY,
    PARAM_COUNT
} wb_param_idx_t;

typedef struct wb_bubble {
    float env;
    float pop_env;
    float age;
    float life;
    float phase;
    float f_start;
    float f_target;
    float chirp_curve;
    float damp;
    float pan;
    float az_phase;
    float az_speed;
    float dist;
    float pop_lp;
    uint8_t tier;
} wb_bubble_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    wb_bubble_t voices[WB_VOICES];
    double spawn_accum;

    /* Organische Makro-Dynamik: Leere -> Bündel -> Abklingen */
    float macro_env;
    float macro_target;
    double macro_timer;
    int swarm_left;
    float swarm_pan_center;
    float swarm_freq_center;

    float still_l1, still_l2, still_l3;
    float still_r1, still_r2, still_r3;
    float morph_lfo_a, morph_lfo_b, morph_lfo_c;

    float* tank_l;
    float* tank_r;
    uint32_t tank_cap;
    uint32_t tank_idx;
    float tank_lp_l, tank_lp_r;

    float* ap_l[WB_AP_TAPS];
    float* ap_r[WB_AP_TAPS];
    uint32_t ap_cap[WB_AP_TAPS];
    uint32_t ap_idx[WB_AP_TAPS];

    float dc1_xl, dc1_xr, dc1_yl, dc1_yr;
    float dc2_xl, dc2_xr, dc2_yl, dc2_yr;
    float prev_l, prev_r;
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",        "Base Hz",        "Hz", "Core",   60.0f, 900.0f, 230.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",           "Rate",           "",   "Motion",  0.0f,   1.0f, 0.24f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",         "Timbre",         "",   "Timbre",  0.0f,   1.0f, 0.46f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",          "Space",          "",   "Space",   0.0f,   1.0f, 0.76f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",          "Level",          "",   "Output",  0.0f,   1.0f, 0.75f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "mode",           "Bubble Mode",    "",   "Core",    0.0f,   5.0f, 0.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "morph",          "Stereo Morph",   "",   "Space",   0.0f,   1.0f, 0.78f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "bubble_density", "Bubble Density", "",   "Hydro",   0.0f,   1.0f, 0.34f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

static inline float flush_denormal(float x) {
    return (fabsf(x) < 1e-20f) ? 0.0f : x;
}

static inline float wrap01(float x) {
    x -= floorf(x);
    return (x < 0.0f) ? (x + 1.0f) : x;
}

static uint64_t xorshift64(uint64_t* s) {
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline float rng_unit(uint64_t* s) {
    return (float)((xorshift64(s) >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rng_signed(uint64_t* s) {
    return rng_unit(s) * 2.0f - 1.0f;
}

static void wb_free_space(synaps_dsp_instance_t* inst) {
    free(inst->tank_l);
    free(inst->tank_r);
    inst->tank_l = inst->tank_r = NULL;
    inst->tank_cap = 0u;
    for (uint32_t t = 0u; t < WB_AP_TAPS; ++t) {
        free(inst->ap_l[t]);
        free(inst->ap_r[t]);
        inst->ap_l[t] = inst->ap_r[t] = NULL;
        inst->ap_cap[t] = 0u;
        inst->ap_idx[t] = 0u;
    }
}

static void wb_alloc_space(synaps_dsp_instance_t* inst, double sr) {
    wb_free_space(inst);
    uint32_t tcap = (uint32_t)(sr * (double)WB_TANK_SEC) + 64u;
    if (tcap < 512u) tcap = 512u;
    inst->tank_l = (float*)calloc(tcap, sizeof(float));
    inst->tank_r = (float*)calloc(tcap, sizeof(float));
    inst->tank_cap = (inst->tank_l && inst->tank_r) ? tcap : 0u;
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    const float base_ms_l[WB_AP_TAPS] = { 17.3f, 29.7f, 47.9f, 76.1f };
    const float base_ms_r[WB_AP_TAPS] = { 23.3f, 38.9f, 59.3f, 89.7f };
    for (uint32_t t = 0u; t < WB_AP_TAPS; ++t) {
        uint32_t cl = (uint32_t)(sr * (double)base_ms_l[t] * 0.001) + 8u;
        uint32_t cr = (uint32_t)(sr * (double)base_ms_r[t] * 0.001) + 8u;
        if (cl < 32u) cl = 32u;
        if (cr < 32u) cr = 32u;
        inst->ap_l[t] = (float*)calloc(cl, sizeof(float));
        inst->ap_r[t] = (float*)calloc(cr, sizeof(float));
        inst->ap_cap[t] = (inst->ap_l[t] && inst->ap_r[t]) ? ((cl < cr) ? cl : cr) : 0u;
        inst->ap_idx[t] = 0u;
    }
}

static synaps_dsp_status_t wb_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed ^ 0xD6E8FEB86659FD93ULL;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->smooth[i] = inst->params[i];

    for (uint32_t v = 0u; v < WB_VOICES; ++v) {
        wb_bubble_t* b = &inst->voices[v];
        b->env = 0.02f * rng_unit(&inst->rng_state);
        b->pop_env = 0.0f;
        b->age = 0.0f;
        b->life = 0.04f;
        b->phase = rng_unit(&inst->rng_state);
        b->f_start = 130.0f + 520.0f * rng_unit(&inst->rng_state);
        b->f_target = b->f_start * (0.96f + 0.14f * rng_unit(&inst->rng_state));
        b->chirp_curve = 0.8f + 1.4f * rng_unit(&inst->rng_state);
        b->damp = 45.0f;
        b->pan = rng_signed(&inst->rng_state) * 0.98f;
        b->az_phase = rng_unit(&inst->rng_state);
        b->az_speed = 0.003f + 0.016f * rng_unit(&inst->rng_state);
        b->dist = 0.25f + 0.75f * rng_unit(&inst->rng_state);
        b->pop_lp = 0.0f;
        b->tier = (uint8_t)(v % 3u);
    }

    inst->spawn_accum = 0.0;
    inst->macro_env = 0.45f;
    inst->macro_target = 0.65f;
    inst->macro_timer = 0.0;
    inst->swarm_left = 0;
    inst->swarm_pan_center = 0.0f;
    inst->swarm_freq_center = 260.0f;

    inst->still_l1 = inst->still_l2 = inst->still_l3 = 0.0f;
    inst->still_r1 = inst->still_r2 = inst->still_r3 = 0.0f;
    inst->morph_lfo_a = rng_unit(&inst->rng_state);
    inst->morph_lfo_b = rng_unit(&inst->rng_state);
    inst->morph_lfo_c = rng_unit(&inst->rng_state);

    if (inst->tank_l && inst->tank_cap > 0u) memset(inst->tank_l, 0, inst->tank_cap * sizeof(float));
    if (inst->tank_r && inst->tank_cap > 0u) memset(inst->tank_r, 0, inst->tank_cap * sizeof(float));
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    for (uint32_t t = 0u; t < WB_AP_TAPS; ++t) {
        if (inst->ap_l[t] && inst->ap_cap[t] > 0u) memset(inst->ap_l[t], 0, inst->ap_cap[t] * sizeof(float));
        if (inst->ap_r[t] && inst->ap_cap[t] > 0u) memset(inst->ap_r[t], 0, inst->ap_cap[t] * sizeof(float));
        inst->ap_idx[t] = 0u;
    }

    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->prev_l = inst->prev_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t wb_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    wb_alloc_space(inst, sr);
    wb_reset(inst, 1337ULL);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void wb_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    wb_free_space(inst);
    free(inst);
}

static synaps_dsp_status_t wb_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    wb_alloc_space(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t wb_get_param_count(const synaps_dsp_instance_t* inst) { (void)inst; return PARAM_COUNT; }
static synaps_dsp_status_t wb_get_param_info(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    if (!out || idx >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out = g_params[idx];
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t wb_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= PARAM_COUNT || isnan(val) || isinf(val)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(val, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float wb_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (!inst || idx >= PARAM_COUNT) ? 0.0f : inst->params[idx];
}
static void wb_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    (void)inst;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->audio_inputs = 0u;
    out->audio_outputs = 2u;
    out->mod_inputs = 4u;
    out->mod_outputs = 0u;
}

static inline float wb_ap_step(float* buf, uint32_t cap, uint32_t* idx, float x, float g) {
    if (!buf || cap < 4u) return x;
    uint32_t i = *idx;
    float d = buf[i];
    float v = x + g * d;
    buf[i] = flush_denormal(v);
    *idx = (i + 1u) % cap;
    return flush_denormal(d - g * v);
}

static synaps_dsp_status_t wb_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float smooth_a = clampf(WB_TWO_PI * 1.4f * inv_sr, 0.00003f, 0.02f);
    float dc1_r = expf(-WB_TWO_PI * 16.0f * inv_sr);
    float dc2_r = expf(-WB_TWO_PI * 5.5f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;

        inst->morph_lfo_a = wrap01(inst->morph_lfo_a + 0.007f * inv_sr);
        inst->morph_lfo_b = wrap01(inst->morph_lfo_b + 0.0115f * inv_sr);
        inst->morph_lfo_c = wrap01(inst->morph_lfo_c + 0.0048f * inv_sr);
        float drift_a = sinf(inst->morph_lfo_a * WB_TWO_PI);
        float drift_b = sinf(inst->morph_lfo_b * WB_TWO_PI);
        float drift_c = sinf(inst->morph_lfo_c * WB_TWO_PI);

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch * 0.65f), 60.0f, 900.0f);
        float rate_n  = clampf(inst->smooth[PARAM_RATE] + 0.18f * mod_rate, 0.0f, 1.0f);
        float timb_n  = clampf(inst->smooth[PARAM_TIMBRE] + 0.18f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.18f * mod_space, 0.0f, 1.0f);
        float level_n = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float morph_n = clampf(inst->smooth[PARAM_MORPH], 0.0f, 1.0f);
        float dens_n  = clampf(inst->smooth[PARAM_BUBBLE_DENSITY], 0.0f, 1.0f);
        uint32_t mode = (uint32_t)clampf(floorf(inst->smooth[PARAM_MODE] + 0.5f), 0.0f, 5.0f);

        float f_lo = 0.45f, f_hi = 2.15f, damp_base = 46.0f, chirp_span = 0.10f, pop_w = 0.18f, mode_gain = 1.45f;
        if (mode == 0u) {        /* Percolate */
            f_lo = 0.45f; f_hi = 2.15f; damp_base = 44.0f; chirp_span = 0.10f; pop_w = 0.17f; mode_gain = 1.55f;
        } else if (mode == 1u) { /* Fizz */
            f_lo = 0.95f; f_hi = 3.20f; damp_base = 86.0f; chirp_span = 0.06f; pop_w = 0.28f; mode_gain = 1.85f;
        } else if (mode == 2u) { /* Cavitation */
            f_lo = 0.28f; f_hi = 1.35f; damp_base = 30.0f; chirp_span = 0.14f; pop_w = 0.16f; mode_gain = 1.45f;
        } else if (mode == 3u) { /* Kettle */
            f_lo = 0.65f; f_hi = 2.60f; damp_base = 58.0f; chirp_span = 0.12f; pop_w = 0.20f; mode_gain = 1.95f;
        } else if (mode == 4u) { /* Foam */
            f_lo = 0.85f; f_hi = 3.00f; damp_base = 72.0f; chirp_span = 0.07f; pop_w = 0.25f; mode_gain = 1.80f;
        } else {                 /* Submerged */
            f_lo = 0.34f; f_hi = 1.50f; damp_base = 36.0f; chirp_span = 0.06f; pop_w = 0.13f; mode_gain = 1.80f;
        }

        /* Makro-Dynamik: Phasen mit Leere, Einzel-Blasen und dichten Bündeln */
        inst->macro_timer -= (double)inv_sr;
        if (inst->macro_timer <= 0.0) {
            float r = rng_unit(&inst->rng_state);
            if (r < 0.26f) {
                /* Ruhe / Leere */
                inst->macro_target = 0.04f + 0.12f * rng_unit(&inst->rng_state);
                inst->macro_timer = 1.6 + 4.8 * (double)rng_unit(&inst->rng_state);
                inst->swarm_left = 0;
            } else if (r < 0.72f) {
                /* Streuung */
                inst->macro_target = 0.25f + 0.45f * rng_unit(&inst->rng_state);
                inst->macro_timer = 1.8 + 4.2 * (double)rng_unit(&inst->rng_state);
                inst->swarm_left = 0;
            } else {
                /* Gebündelter Schwarm (ohne Arpeggio-Tonleiter) */
                inst->macro_target = 0.78f + 0.22f * rng_unit(&inst->rng_state);
                inst->macro_timer = 1.2 + 3.0 * (double)rng_unit(&inst->rng_state);
                inst->swarm_left = 8 + (int)(rng_unit(&inst->rng_state) * 18.0f);
                inst->swarm_pan_center = rng_signed(&inst->rng_state) * 0.85f;
                inst->swarm_freq_center = base_hz * (f_lo + (f_hi - f_lo) * rng_unit(&inst->rng_state));
            }
        }
        float macro_a = clampf(WB_TWO_PI * 0.55f * inv_sr, 0.00001f, 0.008f);
        inst->macro_env += (inst->macro_target - inst->macro_env) * macro_a;

        double base_spawn = 2.0 + 46.0 * (double)dens_n * (0.20 + 1.15 * (double)rate_n);
        double spawn_hz = base_spawn * (double)(0.05f + 1.65f * inst->macro_env * inst->macro_env);
        if (inst->swarm_left > 0) spawn_hz *= 2.1;
        inst->spawn_accum += spawn_hz * (double)inv_sr;

        while (inst->spawn_accum >= 1.0) {
            inst->spawn_accum -= 1.0;
            uint32_t slot = (uint32_t)(rng_unit(&inst->rng_state) * (float)WB_VOICES) % WB_VOICES;
            float min_env = 1e9f;
            for (uint32_t k = 0u; k < 6u; ++k) {
                uint32_t cand = (slot + k * 7u) % WB_VOICES;
                if (inst->voices[cand].env < min_env) {
                    min_env = inst->voices[cand].env;
                    slot = cand;
                }
            }

            wb_bubble_t* b = &inst->voices[slot];
            float u1 = rng_unit(&inst->rng_state);
            float u2 = rng_unit(&inst->rng_state);
            float u3 = rng_unit(&inst->rng_state);

            if (inst->swarm_left > 0) {
                /* Gebündelt im Raum, aber zufällig in Größe & Richtung (kein Arpeggio) */
                float spread = powf(2.0f, (u1 * 2.0f - 1.0f) * (0.55f + 0.65f * timb_n));
                b->f_start = clampf(inst->swarm_freq_center * spread, 75.0f, 3400.0f);
                b->pan     = clampf(inst->swarm_pan_center + rng_signed(&inst->rng_state) * 0.45f, -0.98f, 0.98f);
                inst->swarm_left--;
            } else {
                float log_span = powf(2.0f, (u1 * 1.85f - 0.55f) * (0.6f + 0.7f * timb_n));
                float mid_f = base_hz * (0.5f * (f_lo + f_hi)) * log_span;
                b->f_start = clampf(mid_f, 75.0f, 3400.0f);
                b->pan     = rng_signed(&inst->rng_state) * (0.65f + 0.33f * morph_n);
            }

            float dir = (u2 < 0.78f) ? 1.0f : -0.65f;
            float hub = 1.0f + dir * chirp_span * (0.3f + 1.1f * u3) * (0.4f + 0.8f * timb_n);
            b->f_target = clampf(b->f_start * hub, 80.0f, 3800.0f);
            b->chirp_curve = 0.65f + 1.9f * rng_unit(&inst->rng_state);

            float size_k = clampf(250.0f / fmaxf(75.0f, b->f_start), 0.40f, 2.0f);
            b->damp     = damp_base * (0.50f + 1.15f * rng_unit(&inst->rng_state)) / clampf(size_k, 0.60f, 1.55f);
            b->life     = clampf((1.8f + 2.6f * rng_unit(&inst->rng_state)) / fmaxf(16.0f, b->damp), 0.012f, 0.22f);
            b->dist     = 0.22f + 0.78f * rng_unit(&inst->rng_state);
            b->az_phase = rng_unit(&inst->rng_state);
            b->az_speed = (0.002f + 0.020f * rng_unit(&inst->rng_state)) * (0.3f + 0.9f * rate_n);
            b->env      = (0.20f + 0.80f * rng_unit(&inst->rng_state)) * clampf(0.35f + 0.85f * inst->macro_env, 0.2f, 1.2f);
            b->pop_env  = b->env * (0.22f + 0.58f * rng_unit(&inst->rng_state));
            b->age      = 0.0f;
            b->phase    = rng_unit(&inst->rng_state);
            b->tier     = (b->f_start < 210.0f) ? 0u : (b->f_start < 760.0f ? 1u : 2u);
        }

        float bl = 0.0f, br = 0.0f;
        for (uint32_t v = 0u; v < WB_VOICES; ++v) {
            wb_bubble_t* b = &inst->voices[v];
            if (b->env <= 1e-4f && b->pop_env <= 1e-4f) continue;
            b->age += inv_sr;
            b->az_phase = wrap01(b->az_phase + b->az_speed * inv_sr);

            float t_norm = clampf(b->age / fmaxf(0.008f, b->life), 0.0f, 1.0f);
            float f_inst = b->f_start + (b->f_target - b->f_start) * powf(t_norm, b->chirp_curve);
            b->phase = wrap01(b->phase + f_inst * inv_sr);

            float atk = clampf(b->age * 480.0f, 0.0f, 1.0f);
            float tone = sinf(b->phase * WB_TWO_PI) * atk * b->env * 0.16f;

            float n_pop = rng_signed(&inst->rng_state);
            float a_pop = clampf(WB_TWO_PI * clampf(f_inst * 1.25f, 190.0f, 1900.0f) * inv_sr, 0.007f, 0.22f);
            b->pop_lp = flush_denormal(b->pop_lp + a_pop * (n_pop - b->pop_lp));
            float pop = b->pop_lp * b->pop_env * pop_w * 0.14f;

            b->env = flush_denormal(b->env * expf(-b->damp * inv_sr));
            b->pop_env = flush_denormal(b->pop_env * expf(-(b->damp * 2.5f) * inv_sr));

            float s = (tone + pop) * (1.18f - 0.62f * b->dist);
            float pan_eff = clampf(b->pan + 0.22f * sinf(b->az_phase * WB_TWO_PI) * morph_n, -0.98f, 0.98f);
            float ang = (pan_eff * 0.5f + 0.5f) * 1.5707963f;
            float tier_scale = (b->tier == 0u) ? 1.18f : (b->tier == 1u ? 1.06f : 0.98f);
            bl += s * cosf(ang) * tier_scale;
            br += s * sinf(ang) * tier_scale;
        }

        /* Ruhiges, verbindendes Wasserbett (leicht korreliert für Phasenstabilität) */
        float nl = rng_signed(&inst->rng_state);
        float nr = rng_signed(&inst->rng_state);
        float n_mid = 0.65f * nl + 0.35f * nr;
        float a_s1 = clampf(WB_TWO_PI * 130.0f * inv_sr, 0.001f, 0.06f);
        float a_s2 = clampf(WB_TWO_PI * 52.0f * inv_sr, 0.0005f, 0.03f);
        float a_s3 = clampf(WB_TWO_PI * 24.0f * inv_sr, 0.0003f, 0.016f);
        inst->still_l1 = flush_denormal(inst->still_l1 + a_s1 * (0.7f * nl + 0.3f * n_mid - inst->still_l1));
        inst->still_l2 = flush_denormal(inst->still_l2 + a_s2 * (inst->still_l1 - inst->still_l2));
        inst->still_l3 = flush_denormal(inst->still_l3 + a_s3 * (inst->still_l2 - inst->still_l3));
        inst->still_r1 = flush_denormal(inst->still_r1 + a_s1 * (0.7f * nr + 0.3f * n_mid - inst->still_r1));
        inst->still_r2 = flush_denormal(inst->still_r2 + a_s2 * (inst->still_r1 - inst->still_r2));
        inst->still_r3 = flush_denormal(inst->still_r3 + a_s3 * (inst->still_r2 - inst->still_r3));

        float bed_l = inst->still_l3 * 0.11f + (inst->still_l2 - inst->still_l3) * 0.035f;
        float bed_r = inst->still_r3 * 0.11f + (inst->still_r2 - inst->still_r3) * 0.035f;

        float sig_l = bl + bed_l;
        float sig_r = br + bed_r;

        float apl = sig_l, apr = sig_r;
        const float ap_g[WB_AP_TAPS] = { 0.52f, 0.48f, 0.44f, 0.40f };
        for (uint32_t t = 0u; t < WB_AP_TAPS; ++t) {
            apl = wb_ap_step(inst->ap_l[t], inst->ap_cap[t], &inst->ap_idx[t], apl, ap_g[t]);
            apr = wb_ap_step(inst->ap_r[t], inst->ap_cap[t], &inst->ap_idx[t], apr, ap_g[t]);
        }

        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->tank_l && inst->tank_r && inst->tank_cap > 64u) {
            uint32_t cap = inst->tank_cap;
            uint32_t dl = (uint32_t)clampf((float)sr * (0.35f + 1.85f * space_n + 0.08f * drift_a), 24.0f, (float)(cap - 8u));
            uint32_t dr = (uint32_t)clampf((float)sr * (0.52f + 2.35f * space_n + 0.08f * drift_b), 24.0f, (float)(cap - 8u));
            float tl = inst->tank_l[(inst->tank_idx + cap - dl) % cap];
            float tr = inst->tank_r[(inst->tank_idx + cap - dr) % cap];
            float da = clampf(WB_TWO_PI * (620.0f + 980.0f * timb_n + 160.0f * drift_c) * inv_sr, 0.004f, 0.22f);
            inst->tank_lp_l = flush_denormal(inst->tank_lp_l + da * (tl - inst->tank_lp_l));
            inst->tank_lp_r = flush_denormal(inst->tank_lp_r + da * (tr - inst->tank_lp_r));
            float fb = clampf(0.26f + 0.42f * space_n, 0.0f, 0.64f);
            inst->tank_l[inst->tank_idx] = tanhf((apl * 0.70f + inst->tank_lp_r * fb) * 0.85f);
            inst->tank_r[inst->tank_idx] = tanhf((apr * 0.70f + inst->tank_lp_l * fb) * 0.85f);
            inst->tank_idx = (inst->tank_idx + 1u) % cap;
            wet_l = inst->tank_lp_l;
            wet_r = inst->tank_lp_r;
        }

        float wet_mix = clampf(0.32f + 0.46f * space_n, 0.0f, 0.78f);
        float ml = (sig_l * 0.66f + apl * 0.34f) * (1.0f - 0.20f * wet_mix) + wet_l * wet_mix;
        float mr = (sig_r * 0.66f + apr * 0.34f) * (1.0f - 0.20f * wet_mix) + wet_r * wet_mix;

        float width = 0.92f + 0.42f * morph_n;
        float mid = 0.5f * (ml + mr);
        float side = 0.5f * (ml - mr) * width;
        ml = mid + side;
        mr = mid - side;

        float d1l = flush_denormal(ml - inst->dc1_xl + dc1_r * inst->dc1_yl);
        inst->dc1_xl = ml; inst->dc1_yl = d1l;
        float d1r = flush_denormal(mr - inst->dc1_xr + dc1_r * inst->dc1_yr);
        inst->dc1_xr = mr; inst->dc1_yr = d1r;

        float d2l = flush_denormal(d1l - inst->dc2_xl + dc2_r * inst->dc2_yl);
        inst->dc2_xl = d1l; inst->dc2_yl = d2l;
        float d2r = flush_denormal(d1r - inst->dc2_xr + dc2_r * inst->dc2_yr);
        inst->dc2_xr = d1r; inst->dc2_yr = d2r;

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.78f) * 1.25f * mode_gain);
        float yl = tanhf(d2l * gain);
        float yr = tanhf(d2r * gain);

        const float max_slew = 0.24f;
        yl = inst->prev_l + clampf(yl - inst->prev_l, -max_slew, max_slew);
        yr = inst->prev_r + clampf(yr - inst->prev_r, -max_slew, max_slew);
        inst->prev_l = yl; inst->prev_r = yr;

        out_l[i] = clampf(yl, -0.98f, 0.98f);
        out_r[i] = clampf(yr, -0.98f, 0.98f);
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    wb_create, wb_destroy, wb_reset, wb_set_sample_rate,
    wb_get_io_spec, wb_get_param_count, wb_get_param_info,
    wb_set_param, wb_get_param, wb_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
