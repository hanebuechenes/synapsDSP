#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef WATER_CORE_TWO_PI
#define WATER_CORE_TWO_PI 6.28318530717958647692f
#endif

#define WC_NUM_VOICES 6u
#define WC_NUM_BUBBLES 8u
#define WC_MAX_DLY_SEC 2.4f

typedef enum water_core_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_MODE,
    PARAM_MORPH,
    PARAM_BUBBLE_DENSITY,
    PARAM_COUNT
} water_core_param_idx_t;

typedef struct wc_bubble {
    float radius_m;
    float target_radius_m;
    float env;
    float phase;
    float pan;
    float decay_rate;
    uint32_t age;
    uint32_t life;
} wc_bubble_t;

typedef struct wc_voice {
    float phase;
    float detune_ratio;
    float pan;
    float lfo_phase;
    float lfo_rate_hz;
    float lp_state;
} wc_voice_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;
    uint64_t sample_counter;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    /* Multi-LFO & Morph-Zustaende */
    float lfo_flow;
    float lfo_swirl;
    float lfo_tide;
    float lfo_morph;

    /* Turbulenz-Kaskade (Kolmogorov-inspiriert) */
    float turb_lp1;
    float turb_lp2;
    float turb_lp3;
    float spray_hp;
    float spray_bp;

    /* Stimmen & Minnaert-Blasenbank */
    wc_voice_t voices[WC_NUM_VOICES];
    wc_bubble_t bubbles[WC_NUM_BUBBLES];
    double bubble_accum;

    /* Stereo-Delay / Hydro-Raum */
    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float dly_lp_l;
    float dly_lp_r;

    /* 3-Band Hydro-Filter & Ableitung */
    float mid_bp_low, mid_bp_band;
    float prev_flow_env;
    float surf_phase;

    /* Mikro-Kiesel-Kammfilter (L/R entkoppelt) */
    float* peb_l;
    float* peb_r;
    uint32_t peb_cap;
    uint32_t peb_idx;
    float peb_ap_l, peb_ap_r;

    /* 2-Stage DC-Blocker + Slew-Guard */
    float dc1_xl, dc1_xr, dc1_yl, dc1_yr;
    float dc2_xl, dc2_xr, dc2_yl, dc2_yr;
    float rw_surf_rate;
    float rw_cut_bias;
    float rw_crest_env;
    float splash_env_l, splash_env_r;
    float splash_lp_l, splash_lp_r;
    float splash_f_l, splash_f_r;
    float prev_out_l, prev_out_r;
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",        "Base Hz",        "Hz", "Core",   28.0f, 420.0f, 65.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",           "Rate",           "",   "Motion",  0.0f,   1.0f, 0.35f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",         "Timbre",         "",   "Timbre",  0.0f,   1.0f, 0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",          "Space",          "",   "Space",   0.0f,   1.0f, 0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",          "Level",          "",   "Output",  0.0f,   1.0f, 0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "mode",           "Water Mode",     "",   "Core",    0.0f,   5.0f, 0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "morph",          "Stereo Morph",   "",   "Space",   0.0f,   1.0f, 0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "bubble_density", "Bubble Density", "",   "Hydro",   0.0f,   1.0f, 0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float flush_denormal(float x) {
    return (fabsf(x) < 1e-20f) ? 0.0f : x;
}

static inline float wrap01(float x) {
    x = x - floorf(x);
    if (x < 0.0f) x += 1.0f;
    return x;
}

static uint64_t xorshift64(uint64_t* state) {
    uint64_t x = *state ? *state : 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    *state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline float rng_unit(uint64_t* state) {
    return (float)((xorshift64(state) >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rng_signed(uint64_t* state) {
    return rng_unit(state) * 2.0f - 1.0f;
}

/* Minnaert-Frequenz f0 = (1 / (2*pi*R)) * sqrt(3 * gamma * P0 / rho) */
static float minnaert_hz(float radius_m, float depth_m) {
    const float gamma = 1.4f;
    const float rho = 1000.0f;
    const float p0 = 101325.0f + rho * 9.81f * clampf(depth_m, 0.0f, 40.0f);
    float r = clampf(radius_m, 0.0004f, 0.06f);
    float f0 = (1.0f / (WATER_CORE_TWO_PI * r)) * sqrtf((3.0f * gamma * p0) / rho);
    return clampf(f0, 85.0f, 6800.0f);
}

static void water_core_alloc_delay(synaps_dsp_instance_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)WC_MAX_DLY_SEC) + 32u;
    if (cap < 256u) cap = 256u;
    free(inst->dly_l);
    free(inst->dly_r);
    inst->dly_l = (float*)calloc(cap, sizeof(float));
    inst->dly_r = (float*)calloc(cap, sizeof(float));
    inst->dly_cap = (inst->dly_l && inst->dly_r) ? cap : 0u;
    inst->dly_idx = 0u;
    inst->dly_lp_l = 0.0f;
    inst->dly_lp_r = 0.0f;

    uint32_t p_cap = (uint32_t)(sr * 0.025) + 16u;
    if (p_cap < 128u) p_cap = 128u;
    free(inst->peb_l);
    free(inst->peb_r);
    inst->peb_l = (float*)calloc(p_cap, sizeof(float));
    inst->peb_r = (float*)calloc(p_cap, sizeof(float));
    inst->peb_cap = (inst->peb_l && inst->peb_r) ? p_cap : 0u;
    inst->peb_idx = 0u;
    inst->peb_ap_l = inst->peb_ap_r = 0.0f;
}

static synaps_dsp_status_t water_core_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed ^ 0xD1B54A32D192ED03ULL;
    inst->sample_counter = 0ULL;
    inst->bubble_accum = 0.0;

    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }

    inst->lfo_flow = rng_unit(&inst->rng_state);
    inst->lfo_swirl = rng_unit(&inst->rng_state);
    inst->lfo_tide = rng_unit(&inst->rng_state);
    inst->lfo_morph = rng_unit(&inst->rng_state);

    inst->turb_lp1 = inst->turb_lp2 = inst->turb_lp3 = 0.0f;
    inst->spray_hp = inst->spray_bp = 0.0f;

    const float detunes[WC_NUM_VOICES] = { 0.5f, 1.0f, 1.003f, 1.498f, 2.002f, 2.996f };
    const float pans[WC_NUM_VOICES]    = { -0.25f, 0.25f, -0.78f, 0.72f, -0.55f, 0.85f };
    const float rates[WC_NUM_VOICES]   = { 0.031f, 0.047f, 0.073f, 0.11f, 0.17f, 0.23f };

    for (uint32_t v = 0u; v < WC_NUM_VOICES; ++v) {
        inst->voices[v].phase = rng_unit(&inst->rng_state);
        inst->voices[v].detune_ratio = detunes[v];
        inst->voices[v].pan = pans[v];
        inst->voices[v].lfo_phase = rng_unit(&inst->rng_state);
        inst->voices[v].lfo_rate_hz = rates[v];
        inst->voices[v].lp_state = 0.0f;
    }

    for (uint32_t b = 0u; b < WC_NUM_BUBBLES; ++b) {
        inst->bubbles[b].radius_m = 0.004f + 0.002f * (float)b;
        inst->bubbles[b].target_radius_m = inst->bubbles[b].radius_m;
        inst->bubbles[b].env = 0.0f;
        inst->bubbles[b].phase = rng_unit(&inst->rng_state);
        inst->bubbles[b].pan = clampf(((float)b / (float)(WC_NUM_BUBBLES - 1u)) * 2.0f - 1.0f, -0.95f, 0.95f);
        inst->bubbles[b].decay_rate = 12.0f;
        inst->bubbles[b].age = 0u;
        inst->bubbles[b].life = 1u;
    }

    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, inst->dly_cap * sizeof(float));
    inst->dly_idx = 0u;
    inst->dly_lp_l = inst->dly_lp_r = 0.0f;

    inst->mid_bp_low = inst->mid_bp_band = 0.0f;
    inst->prev_flow_env = 0.0f;
    inst->surf_phase = rng_unit(&inst->rng_state);
    if (inst->peb_l && inst->peb_cap > 0u) memset(inst->peb_l, 0, inst->peb_cap * sizeof(float));
    if (inst->peb_r && inst->peb_cap > 0u) memset(inst->peb_r, 0, inst->peb_cap * sizeof(float));
    inst->peb_idx = 0u;
    inst->peb_ap_l = inst->peb_ap_r = 0.0f;

    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->rw_surf_rate = 0.0f;
    inst->rw_cut_bias = 0.0f;
    inst->rw_crest_env = 0.0f;
    inst->splash_env_l = inst->splash_env_r = 0.0f;
    inst->splash_lp_l = inst->splash_lp_r = 0.0f;
    inst->splash_f_l = 620.0f;
    inst->splash_f_r = 790.0f;
    inst->prev_out_l = inst->prev_out_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_core_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->params[i] = g_params[i].default_val;
    }
    water_core_alloc_delay(inst, sr);
    water_core_reset(inst, 1337ULL);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void water_core_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    free(inst->dly_l);
    free(inst->dly_r);
    free(inst->peb_l);
    free(inst->peb_r);
    free(inst);
}

static synaps_dsp_status_t water_core_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    water_core_alloc_delay(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t water_core_get_param_count(const synaps_dsp_instance_t* inst) {
    (void)inst;
    return PARAM_COUNT;
}

static synaps_dsp_status_t water_core_get_param_info(const synaps_dsp_instance_t* inst, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)inst;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t water_core_set_param(synaps_dsp_instance_t* inst, uint32_t index, float value) {
    if (!inst || index >= PARAM_COUNT || isnan(value) || isinf(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float water_core_get_param(const synaps_dsp_instance_t* inst, uint32_t index) {
    if (!inst || index >= PARAM_COUNT) return 0.0f;
    return inst->params[index];
}

static void water_core_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out_spec) {
    (void)inst;
    if (!out_spec) return;
    memset(out_spec, 0, sizeof(*out_spec));
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
}

static synaps_dsp_status_t water_core_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) {
        return SYNAPS_DSP_ERR_INVALID_ARG;
    }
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

    float smooth_a = clampf(WATER_CORE_TWO_PI * 8.0f * inv_sr, 0.0002f, 0.08f);
    float dc1_r = expf(-WATER_CORE_TWO_PI * 20.0f * inv_sr);
    float dc2_r = expf(-WATER_CORE_TWO_PI * 7.5f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;
        }

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch * 0.75f), 28.0f, 420.0f);
        float rate_n  = clampf(inst->smooth[PARAM_RATE] + 0.30f * mod_rate, 0.0f, 1.0f);
        float timb_n  = clampf(inst->smooth[PARAM_TIMBRE] + 0.30f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.30f * mod_space, 0.0f, 1.0f);
        float level_n = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float morph_n = clampf(inst->smooth[PARAM_MORPH], 0.0f, 1.0f);
        float bub_den = clampf(inst->smooth[PARAM_BUBBLE_DENSITY], 0.0f, 1.0f);
        uint32_t mode = (uint32_t)clampf(floorf(inst->smooth[PARAM_MODE] + 0.5f), 0.0f, 5.0f);

        /* Modusspezifische Gewichtungen */
        float turb_w = 1.10f, bub_w = 0.18f, voice_w = 0.04f, spray_w = 0.78f, depth_m = 1.5f;
        if (mode == 0u) {        /* Stream */
            turb_w = 1.25f; bub_w = 0.14f; voice_w = 0.03f; spray_w = 0.72f; depth_m = 1.0f;
        } else if (mode == 1u) { /* Cavitation */
            turb_w = 0.92f; bub_w = 0.34f; voice_w = 0.02f; spray_w = 0.88f; depth_m = 0.6f;
        } else if (mode == 2u) { /* Abyssal */
            turb_w = 1.15f; bub_w = 0.08f; voice_w = 0.18f; spray_w = 0.22f; depth_m = 24.0f;
        } else if (mode == 3u) { /* Rain / Spray */
            turb_w = 0.85f; bub_w = 0.22f; voice_w = 0.00f; spray_w = 1.45f; depth_m = 0.3f;
        } else if (mode == 4u) { /* Tide / Surf */
            turb_w = 1.22f; bub_w = 0.16f; voice_w = 0.04f; spray_w = 1.05f; depth_m = 2.8f;
        } else {                 /* Hydrophone */
            turb_w = 0.78f; bub_w = 0.24f; voice_w = 0.24f; spray_w = 0.38f; depth_m = 12.0f;
        }

        /* Entkoppelte LFOs */
        inst->lfo_flow  = wrap01(inst->lfo_flow  + (0.04f + 0.42f * rate_n) * inv_sr);
        inst->lfo_swirl = wrap01(inst->lfo_swirl + (0.09f + 0.95f * rate_n) * inv_sr);
        inst->lfo_tide  = wrap01(inst->lfo_tide  + (0.015f + 0.12f * rate_n) * inv_sr);
        inst->lfo_morph = wrap01(inst->lfo_morph + (0.025f + 0.24f * morph_n) * inv_sr);

        float f_flow  = sinf(inst->lfo_flow  * WATER_CORE_TWO_PI);
        float f_swirl = sinf(inst->lfo_swirl * WATER_CORE_TWO_PI);
        float f_tide  = 0.5f + 0.5f * sinf(inst->lfo_tide  * WATER_CORE_TWO_PI);
        float f_morph = sinf(inst->lfo_morph * WATER_CORE_TWO_PI);

        /* Turbulenz-Kaskade */
        float w_noise = rng_signed(&inst->rng_state);
        float c1 = clampf(WATER_CORE_TWO_PI * (140.0f + 680.0f * timb_n) * (1.0f + 0.25f * f_flow) * inv_sr, 0.001f, 0.35f);
        float c2 = clampf(WATER_CORE_TWO_PI * (65.0f + 240.0f * timb_n) * inv_sr, 0.0008f, 0.20f);
        float c3 = clampf(WATER_CORE_TWO_PI * (24.0f + 65.0f * rate_n) * inv_sr, 0.0003f, 0.08f);

        inst->turb_lp1 = flush_denormal(inst->turb_lp1 + c1 * (w_noise - inst->turb_lp1));
        inst->turb_lp2 = flush_denormal(inst->turb_lp2 + c2 * (inst->turb_lp1 - inst->turb_lp2));
        inst->turb_lp3 = flush_denormal(inst->turb_lp3 + c3 * (inst->turb_lp2 - inst->turb_lp3));

        /* Organischer Random-Walk für Tempo, Cutoff und Wellenspitzen */
        float rw_n = rng_signed(&inst->rng_state);
        inst->rw_surf_rate = flush_denormal(inst->rw_surf_rate + (rw_n * 0.08f - inst->rw_surf_rate * 0.45f) * inv_sr);
        inst->rw_cut_bias  = flush_denormal(inst->rw_cut_bias  + (rng_signed(&inst->rng_state) * 0.6f - inst->rw_cut_bias * 0.8f) * inv_sr);
        float crest_trg = (rng_unit(&inst->rng_state) < (0.00018f + 0.00055f * rate_n)) ? 1.0f : 0.0f;
        inst->rw_crest_env = flush_denormal(fmaxf(inst->rw_crest_env * expf(-2.6f * inv_sr), crest_trg * (0.35f + 0.65f * rng_unit(&inst->rng_state))));

        /* Sanfte Wasser-Strömung statt Sturm-Böen */
        float surf_hz = clampf((0.035f + 0.11f * rate_n) * (1.0f + 0.25f * inst->rw_surf_rate), 0.015f, 0.30f);
        inst->surf_phase = wrap01(inst->surf_phase + surf_hz * inv_sr);
        float ph = inst->surf_phase;
        float surf_raw = (ph < 0.42f) ? powf(ph / 0.42f, 1.5f) : powf(1.0f - (ph - 0.42f) / 0.58f, 1.25f);
        float surf_env = clampf(0.68f + 0.32f * (0.45f * surf_raw + 0.35f * f_tide + 0.20f * inst->rw_crest_env), 0.45f, 1.15f);
        float flow_deriv = clampf((surf_env - inst->prev_flow_env) * sr * 0.12f, 0.0f, 0.8f);
        inst->prev_flow_env = surf_env;

        /* Stein-/Wirbel-Mitten: engerer Bandpass für Bach-/Oberflächen-Korn */
        float bp_f = clampf((480.0f + 1350.0f * timb_n) * (0.82f + 0.25f * f_swirl + 0.18f * inst->rw_cut_bias), 240.0f, 2600.0f);
        float f_svf = clampf(WATER_CORE_TWO_PI * bp_f * inv_sr, 0.008f, 0.32f);
        float q_svf = 0.58f + 0.16f * morph_n;
        float hp_svf = w_noise - inst->mid_bp_low - q_svf * inst->mid_bp_band;
        inst->mid_bp_band = flush_denormal(inst->mid_bp_band + f_svf * hp_svf);
        inst->mid_bp_low  = flush_denormal(inst->mid_bp_low  + f_svf * inst->mid_bp_band);
        float eddy_mid = inst->mid_bp_band * (0.62f + 0.24f * f_flow);

        /* Tiefer Wind-Druck (turb_lp3) deutlich zurücknehmen */
        float storm_damp = 0.62f + 0.38f * surf_env;
        float turb_l = (inst->turb_lp2 * 0.42f * (0.82f + 0.18f * f_flow) + inst->turb_lp3 * 0.08f + eddy_mid * 0.78f) * storm_damp;
        float turb_r = (inst->turb_lp2 * 0.42f * (0.82f - 0.18f * f_flow) + inst->turb_lp3 * 0.08f + eddy_mid * 0.62f) * (0.72f + 0.28f * (1.0f - 0.20f * surf_raw));

        /* Sanfte Schaum-/Wasser-Oberfläche ohne Funken-Hochpass */
        float sp_hp_a = clampf(WATER_CORE_TWO_PI * 650.0f * inv_sr, 0.010f, 0.25f);
        float sp_bp_a = clampf(WATER_CORE_TWO_PI * (1250.0f + 1650.0f * timb_n) * inv_sr, 0.012f, 0.32f);
        inst->spray_hp = flush_denormal(inst->spray_hp + sp_hp_a * (w_noise - inst->spray_hp));
        float foam_src = inst->turb_lp1 - inst->spray_hp;
        inst->spray_bp = flush_denormal(inst->spray_bp + sp_bp_a * (foam_src - inst->spray_bp));
        float grain_gate = 0.60f + 0.40f * sinf((float)inst->sample_counter * 0.008f + f_swirl * 1.6f);
        float spray_env = (0.16f + 0.38f * surf_env + 0.35f * flow_deriv) * (0.35f + 0.55f * timb_n) * grain_gate;
        float spray_sig = inst->spray_bp * spray_env * 0.26f;

        /* Plätschern: weiche, leicht fallende Tropfen-/Schwall-Bursts L/R */
        float trg_prob = (0.00025f + 0.0014f * bub_den) * (0.4f + 0.8f * rate_n);
        if (rng_unit(&inst->rng_state) < trg_prob) {
            inst->splash_env_l = fmaxf(inst->splash_env_l, 0.35f + 0.65f * rng_unit(&inst->rng_state));
            inst->splash_f_l = 420.0f + 780.0f * rng_unit(&inst->rng_state);
        }
        if (rng_unit(&inst->rng_state) < trg_prob * 0.92f) {
            inst->splash_env_r = fmaxf(inst->splash_env_r, 0.35f + 0.65f * rng_unit(&inst->rng_state));
            inst->splash_f_r = 480.0f + 860.0f * rng_unit(&inst->rng_state);
        }
        inst->splash_f_l = clampf(inst->splash_f_l * (1.0f - 1.8f * inv_sr), 180.0f, 1800.0f);
        inst->splash_f_r = clampf(inst->splash_f_r * (1.0f - 1.8f * inv_sr), 180.0f, 1800.0f);
        float a_sl = clampf(WATER_CORE_TWO_PI * inst->splash_f_l * inv_sr, 0.005f, 0.35f);
        float a_sr = clampf(WATER_CORE_TWO_PI * inst->splash_f_r * inv_sr, 0.005f, 0.35f);
        float n_l = rng_signed(&inst->rng_state);
        float n_r = rng_signed(&inst->rng_state);
        inst->splash_lp_l = flush_denormal(inst->splash_lp_l + a_sl * (n_l - inst->splash_lp_l));
        inst->splash_lp_r = flush_denormal(inst->splash_lp_r + a_sr * (n_r - inst->splash_lp_r));
        inst->splash_env_l = flush_denormal(inst->splash_env_l * expf(-11.5f * inv_sr));
        inst->splash_env_r = flush_denormal(inst->splash_env_r * expf(-10.8f * inv_sr));
        float splash_l = (inst->splash_lp_l - inst->turb_lp2) * inst->splash_env_l * 0.42f;
        float splash_r = (inst->splash_lp_r - inst->turb_lp2) * inst->splash_env_r * 0.42f;

        /* Minnaert-Blasenbank */
        double bub_rate = 0.8 + 8.5 * (double)bub_den * (0.35 + 0.65 * (double)rate_n);
        inst->bubble_accum += bub_rate * (double)inv_sr;
        while (inst->bubble_accum >= 1.0) {
            inst->bubble_accum -= 1.0;
            uint32_t slot = (uint32_t)(rng_unit(&inst->rng_state) * (float)WC_NUM_BUBBLES) % WC_NUM_BUBBLES;
            wc_bubble_t* b = &inst->bubbles[slot];
            float u = rng_unit(&inst->rng_state);
            b->target_radius_m = 0.0009f + 0.026f * powf(1.0f - u, 1.8f) * (1.15f - 0.5f * timb_n);
            if (b->env < 0.05f) b->radius_m = b->target_radius_m * 1.25f;
            b->env = clampf(b->env + 0.45f + 0.45f * rng_unit(&inst->rng_state), 0.0f, 1.0f);
            b->pan = clampf(rng_signed(&inst->rng_state) * (0.45f + 0.50f * space_n), -0.95f, 0.95f);
            b->decay_rate = 8.0f + 22.0f * (1.0f - 0.5f * space_n) * (0.5f + rng_unit(&inst->rng_state));
            b->age = 0u;
            b->life = (uint32_t)(sr * (0.04 + 0.22 * rng_unit(&inst->rng_state)));
        }

        float bub_l = 0.0f, bub_r = 0.0f;
        for (uint32_t b_i = 0u; b_i < WC_NUM_BUBBLES; ++b_i) {
            wc_bubble_t* b = &inst->bubbles[b_i];
            if (b->env <= 1e-5f) continue;
            /* Radius schrumpft beim Aufsteigen -> Pitch-Sweep nach oben */
            b->radius_m += (b->target_radius_m * 0.65f - b->radius_m) * (18.0f * inv_sr);
            float f0 = minnaert_hz(b->radius_m, depth_m);
            b->phase = wrap01(b->phase + f0 * inv_sr);
            float s = sinf(b->phase * WATER_CORE_TWO_PI) * b->env;
            b->env *= expf(-b->decay_rate * inv_sr);
            b->age += 1u;
            if (b->age >= b->life) b->env *= 0.5f;
            float p_ang = (b->pan * 0.5f + 0.5f) * 1.5707963f;
            bub_l += s * cosf(p_ang);
            bub_r += s * sinf(p_ang);
        }
        bub_l *= 0.14f;
        bub_r *= 0.14f;

        /* Multi-Voice Hydro-Harmonien */
        float v_l = 0.0f, v_r = 0.0f;
        for (uint32_t v = 0u; v < WC_NUM_VOICES; ++v) {
            wc_voice_t* vc = &inst->voices[v];
            vc->lfo_phase = wrap01(vc->lfo_phase + vc->lfo_rate_hz * (0.5f + rate_n) * inv_sr);
            float drift = 1.0f + 0.006f * morph_n * sinf(vc->lfo_phase * WATER_CORE_TWO_PI);
            float f_v = clampf(base_hz * vc->detune_ratio * drift, 24.0f, 3600.0f);
            vc->phase = wrap01(vc->phase + f_v * inv_sr);
            float tone = sinf(vc->phase * WATER_CORE_TWO_PI);
            float lp_a = clampf(WATER_CORE_TWO_PI * (180.0f + 1600.0f * timb_n) * inv_sr, 0.002f, 0.45f);
            vc->lp_state = flush_denormal(vc->lp_state + lp_a * (tone - vc->lp_state));
            float pan_eff = clampf(vc->pan + 0.25f * f_morph * ((v & 1u) ? 1.0f : -1.0f), -0.95f, 0.95f);
            float ang = (pan_eff * 0.5f + 0.5f) * 1.5707963f;
            float w_v = (v < 2u) ? 0.35f : 0.14f;
            v_l += vc->lp_state * w_v * cosf(ang);
            v_r += vc->lp_state * w_v * sinf(ang);
        }

        float sig_l = turb_l * turb_w + bub_l * bub_w * 0.65f + v_l * voice_w + spray_sig * spray_w * (0.85f + 0.15f * f_swirl) + splash_l * (0.55f + 0.75f * bub_den);
        float sig_r = turb_r * turb_w + bub_r * bub_w * 0.65f + v_r * voice_w + spray_sig * spray_w * (0.85f - 0.15f * f_swirl) + splash_r * (0.55f + 0.75f * bub_den);

        /* Stereo-Delay / Raum-Morphing */
        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->dly_l && inst->dly_r && inst->dly_cap > 32u) {
            uint32_t cap = inst->dly_cap;
            uint32_t dl = (uint32_t)clampf((float)sr * (0.07f + 0.35f * space_n + 0.03f * f_swirl), 8.0f, (float)(cap - 4u));
            uint32_t dr = (uint32_t)clampf((float)sr * (0.11f + 0.52f * space_n - 0.03f * f_swirl), 8.0f, (float)(cap - 4u));
            uint32_t il = (inst->dly_idx + cap - dl) % cap;
            uint32_t ir = (inst->dly_idx + cap - dr) % cap;
            float tap_l = inst->dly_l[il];
            float tap_r = inst->dly_r[ir];
            float d_lp = clampf(WATER_CORE_TWO_PI * (900.0f + 2600.0f * timb_n) * inv_sr, 0.005f, 0.35f);
            inst->dly_lp_l = flush_denormal(inst->dly_lp_l + d_lp * (tap_l - inst->dly_lp_l));
            inst->dly_lp_r = flush_denormal(inst->dly_lp_r + d_lp * (tap_r - inst->dly_lp_r));
            float fb = clampf(0.18f + 0.42f * space_n, 0.0f, 0.62f);
            inst->dly_l[inst->dly_idx] = tanhf((sig_l + inst->dly_lp_r * fb) * 0.85f);
            inst->dly_r[inst->dly_idx] = tanhf((sig_r + inst->dly_lp_l * fb) * 0.85f);
            inst->dly_idx = (inst->dly_idx + 1u) % cap;
            wet_l = inst->dly_lp_l;
            wet_r = inst->dly_lp_r;
        }

        /* Kiesel-/Ufer-Mikro-Kammfilter vor dem langen Raum */
        float peb_l = sig_l, peb_r = sig_r;
        if (inst->peb_l && inst->peb_r && inst->peb_cap > 32u) {
            uint32_t pcap = inst->peb_cap;
            uint32_t pdl = (uint32_t)clampf((float)sr * (0.0065f + 0.0075f * morph_n + 0.0025f * f_flow), 4.0f, (float)(pcap - 4u));
            uint32_t pdr = (uint32_t)clampf((float)sr * (0.0110f + 0.0095f * morph_n - 0.0025f * f_flow), 4.0f, (float)(pcap - 4u));
            float ptl = inst->peb_l[(inst->peb_idx + pcap - pdl) % pcap];
            float ptr = inst->peb_r[(inst->peb_idx + pcap - pdr) % pcap];
            inst->peb_l[inst->peb_idx] = flush_denormal(sig_l * 0.85f + ptl * 0.09f);
            inst->peb_r[inst->peb_idx] = flush_denormal(sig_r * 0.85f + ptr * 0.09f);
            inst->peb_idx = (inst->peb_idx + 1u) % pcap;
            float p_mix = 0.10f + 0.10f * morph_n;
            peb_l = sig_l * (1.0f - p_mix) + ptl * p_mix;
            peb_r = sig_r * (1.0f - p_mix) + ptr * p_mix;
        }

        float wet_mix = clampf(0.14f + 0.50f * space_n, 0.0f, 0.64f);
        float mix_l = peb_l * (1.0f - 0.20f * wet_mix) + wet_l * wet_mix;
        float mix_r = peb_r * (1.0f - 0.20f * wet_mix) + wet_r * wet_mix;

        /* Mid/Side Stereo-Morphing */
        float width = 0.92f + 0.58f * space_n * (0.35f + 0.65f * morph_n);
        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * width;
        float m_l = mid + side;
        float m_r = mid - side;

        /* 2-Stage DC-Blocker */
        float d1_l = flush_denormal(m_l - inst->dc1_xl + dc1_r * inst->dc1_yl);
        inst->dc1_xl = m_l; inst->dc1_yl = d1_l;
        float d1_r = flush_denormal(m_r - inst->dc1_xr + dc1_r * inst->dc1_yr);
        inst->dc1_xr = m_r; inst->dc1_yr = d1_r;

        float d2_l = flush_denormal(d1_l - inst->dc2_xl + dc2_r * inst->dc2_yl);
        inst->dc2_xl = d1_l; inst->dc2_yl = d2_l;
        float d2_r = flush_denormal(d1_r - inst->dc2_xr + dc2_r * inst->dc2_yr);
        inst->dc2_xr = d1_r; inst->dc2_yr = d2_r;

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.75f) * 1.15f);
        float y_l = tanhf(d2_l * gain);
        float y_r = tanhf(d2_r * gain);

        /* Slew-Guard + harter End-Clamp */
        const float max_slew = 0.12f;
        y_l = inst->prev_out_l + clampf(y_l - inst->prev_out_l, -max_slew, max_slew);
        y_r = inst->prev_out_r + clampf(y_r - inst->prev_out_r, -max_slew, max_slew);
        inst->prev_out_l = y_l;
        inst->prev_out_r = y_r;

        out_l[i] = clampf(y_l, -0.98f, 0.98f);
        out_r[i] = clampf(y_r, -0.98f, 0.98f);
        inst->sample_counter += 1ULL;
    }

    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    water_core_create,
    water_core_destroy,
    water_core_reset,
    water_core_set_sample_rate,
    water_core_get_io_spec,
    water_core_get_param_count,
    water_core_get_param_info,
    water_core_set_param,
    water_core_get_param,
    water_core_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_api;
}
