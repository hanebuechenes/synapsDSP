#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef WH_TWO_PI
#define WH_TWO_PI 6.28318530717958647692f
#endif

#define WH_RES_BANDS 6u
#define WH_TANK_SEC 4.5f
#define WH_AP_TAPS 4u

typedef enum wh_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_MODE,
    PARAM_MORPH,
    PARAM_HYDRO_DENSITY,
    PARAM_COUNT
} wh_param_idx_t;

typedef struct wh_band {
    float lp_l, bp_l;
    float lp_r, bp_r;
    float phase_l, phase_r;
    float freq_mul;
    float drift_hz;
    float q;
    float gain;
} wh_band_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    wh_band_t bands[WH_RES_BANDS];
    float lfo_a, lfo_b, lfo_c;

    /* Ferne Kavitäts-/Kabel-Transienten */
    double pulse_accum;
    float pulse_env_l, pulse_env_r;
    float pulse_freq_l, pulse_freq_r;
    float pulse_ph_l, pulse_ph_r;

    /* Ruhiges Tiefenbett */
    float bed_l1, bed_l2, bed_r1, bed_r2;

    float* tank_l;
    float* tank_r;
    uint32_t tank_cap;
    uint32_t tank_idx;
    float tank_lp_l, tank_lp_r;

    float* ap_l[WH_AP_TAPS];
    float* ap_r[WH_AP_TAPS];
    uint32_t ap_cap[WH_AP_TAPS];
    uint32_t ap_idx[WH_AP_TAPS];

    float dc1_xl, dc1_xr, dc1_yl, dc1_yr;
    float dc2_xl, dc2_xr, dc2_yl, dc2_yr;
    float prev_l, prev_r;
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",       "Base Hz",       "Hz", "Core",   32.0f, 240.0f, 72.0f, 0.5f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",          "Rate",          "",   "Motion",  0.0f,   1.0f, 0.22f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",        "Timbre",        "",   "Timbre",  0.0f,   1.0f, 0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",         "Space",         "",   "Space",   0.0f,   1.0f, 0.78f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",         "Level",         "",   "Output",  0.0f,   1.0f, 0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "mode",          "Hydro Mode",    "",   "Core",    0.0f,   5.0f, 0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "morph",         "Stereo Morph",  "",   "Space",   0.0f,   1.0f, 0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "hydro_density", "Hydro Density", "",   "Hydro",   0.0f,   1.0f, 0.48f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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

static void wh_free_space(synaps_dsp_instance_t* inst) {
    free(inst->tank_l);
    free(inst->tank_r);
    inst->tank_l = inst->tank_r = NULL;
    inst->tank_cap = 0u;
    for (uint32_t t = 0u; t < WH_AP_TAPS; ++t) {
        free(inst->ap_l[t]);
        free(inst->ap_r[t]);
        inst->ap_l[t] = inst->ap_r[t] = NULL;
        inst->ap_cap[t] = 0u;
        inst->ap_idx[t] = 0u;
    }
}

static void wh_alloc_space(synaps_dsp_instance_t* inst, double sr) {
    wh_free_space(inst);
    uint32_t tcap = (uint32_t)(sr * (double)WH_TANK_SEC) + 64u;
    if (tcap < 512u) tcap = 512u;
    inst->tank_l = (float*)calloc(tcap, sizeof(float));
    inst->tank_r = (float*)calloc(tcap, sizeof(float));
    inst->tank_cap = (inst->tank_l && inst->tank_r) ? tcap : 0u;
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    const float base_ms_l[WH_AP_TAPS] = { 19.3f, 33.7f, 53.1f, 81.7f };
    const float base_ms_r[WH_AP_TAPS] = { 25.1f, 41.9f, 64.7f, 94.3f };
    for (uint32_t t = 0u; t < WH_AP_TAPS; ++t) {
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

static synaps_dsp_status_t wh_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : 2026ULL;
    inst->rng_state = inst->seed ^ 0xA5A3564E27F8862DULL;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->smooth[i] = inst->params[i];

    const float mul_table[WH_RES_BANDS]   = { 0.62f, 1.00f, 1.48f, 2.25f, 3.40f, 5.10f };
    const float gain_table[WH_RES_BANDS]  = { 1.15f, 1.00f, 0.85f, 0.68f, 0.48f, 0.32f };
    for (uint32_t b = 0u; b < WH_RES_BANDS; ++b) {
        wh_band_t* band = &inst->bands[b];
        band->lp_l = band->bp_l = band->lp_r = band->bp_r = 0.0f;
        band->phase_l = rng_unit(&inst->rng_state);
        band->phase_r = rng_unit(&inst->rng_state);
        band->freq_mul = mul_table[b];
        band->drift_hz = 0.004f + 0.014f * rng_unit(&inst->rng_state);
        band->q = 0.42f + 0.14f * rng_unit(&inst->rng_state);
        band->gain = gain_table[b];
    }

    inst->lfo_a = rng_unit(&inst->rng_state);
    inst->lfo_b = rng_unit(&inst->rng_state);
    inst->lfo_c = rng_unit(&inst->rng_state);

    inst->pulse_accum = 0.0;
    inst->pulse_env_l = inst->pulse_env_r = 0.0f;
    inst->pulse_freq_l = inst->pulse_freq_r = 95.0f;
    inst->pulse_ph_l = inst->pulse_ph_r = 0.0f;

    inst->bed_l1 = inst->bed_l2 = inst->bed_r1 = inst->bed_r2 = 0.0f;

    if (inst->tank_l && inst->tank_cap > 0u) memset(inst->tank_l, 0, inst->tank_cap * sizeof(float));
    if (inst->tank_r && inst->tank_cap > 0u) memset(inst->tank_r, 0, inst->tank_cap * sizeof(float));
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    for (uint32_t t = 0u; t < WH_AP_TAPS; ++t) {
        if (inst->ap_l[t] && inst->ap_cap[t] > 0u) memset(inst->ap_l[t], 0, inst->ap_cap[t] * sizeof(float));
        if (inst->ap_r[t] && inst->ap_cap[t] > 0u) memset(inst->ap_r[t], 0, inst->ap_cap[t] * sizeof(float));
        inst->ap_idx[t] = 0u;
    }

    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->prev_l = inst->prev_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t wh_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    wh_alloc_space(inst, sr);
    wh_reset(inst, 2026ULL);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void wh_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    wh_free_space(inst);
    free(inst);
}

static synaps_dsp_status_t wh_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    wh_alloc_space(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t wh_get_param_count(const synaps_dsp_instance_t* inst) { (void)inst; return PARAM_COUNT; }
static synaps_dsp_status_t wh_get_param_info(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    if (!out || idx >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out = g_params[idx];
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t wh_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= PARAM_COUNT || isnan(val) || isinf(val)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(val, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float wh_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (!inst || idx >= PARAM_COUNT) ? 0.0f : inst->params[idx];
}
static void wh_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    (void)inst;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->audio_inputs = 0u;
    out->audio_outputs = 2u;
    out->mod_inputs = 4u;
    out->mod_outputs = 0u;
}

static inline float wh_ap_step(float* buf, uint32_t cap, uint32_t* idx, float x, float g) {
    if (!buf || cap < 4u) return x;
    uint32_t i = *idx;
    float d = buf[i];
    float v = x + g * d;
    buf[i] = flush_denormal(v);
    *idx = (i + 1u) % cap;
    return flush_denormal(d - g * v);
}

static synaps_dsp_status_t wh_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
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

    float smooth_a = clampf(WH_TWO_PI * 1.2f * inv_sr, 0.00003f, 0.02f);
    float dc1_r = expf(-WH_TWO_PI * 14.0f * inv_sr);
    float dc2_r = expf(-WH_TWO_PI * 5.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;

        inst->lfo_a = wrap01(inst->lfo_a + 0.006f * inv_sr);
        inst->lfo_b = wrap01(inst->lfo_b + 0.0105f * inv_sr);
        inst->lfo_c = wrap01(inst->lfo_c + 0.0037f * inv_sr);
        float da = sinf(inst->lfo_a * WH_TWO_PI);
        float db = sinf(inst->lfo_b * WH_TWO_PI);
        float dc = sinf(inst->lfo_c * WH_TWO_PI);

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch * 0.6f), 32.0f, 240.0f);
        float rate_n  = clampf(inst->smooth[PARAM_RATE] + 0.18f * mod_rate, 0.0f, 1.0f);
        float timb_n  = clampf(inst->smooth[PARAM_TIMBRE] + 0.18f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.18f * mod_space, 0.0f, 1.0f);
        float level_n = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float morph_n = clampf(inst->smooth[PARAM_MORPH], 0.0f, 1.0f);
        float dens_n  = clampf(inst->smooth[PARAM_HYDRO_DENSITY], 0.0f, 1.0f);
        uint32_t mode = (uint32_t)clampf(floorf(inst->smooth[PARAM_MODE] + 0.5f), 0.0f, 5.0f);

        float hum_w = 0.22f, pulse_hz = 0.45f, pulse_damp = 10.0f, lp_cut = 720.0f, res_k = 0.65f;
        if (mode == 0u) {        /* Abyssal */
            hum_w = 0.24f; pulse_hz = 0.30f; pulse_damp = 7.5f;  lp_cut = 420.0f;  res_k = 0.72f;
        } else if (mode == 1u) { /* Thermocline */
            hum_w = 0.18f; pulse_hz = 0.55f; pulse_damp = 12.0f; lp_cut = 880.0f;  res_k = 0.60f;
        } else if (mode == 2u) { /* Cable Hum */
            hum_w = 0.34f; pulse_hz = 0.22f; pulse_damp = 6.5f;  lp_cut = 540.0f;  res_k = 0.85f;
        } else if (mode == 3u) { /* Trench Drift */
            hum_w = 0.20f; pulse_hz = 0.40f; pulse_damp = 9.0f;  lp_cut = 640.0f;  res_k = 0.68f;
        } else if (mode == 4u) { /* Silt Echo */
            hum_w = 0.16f; pulse_hz = 0.85f; pulse_damp = 15.0f; lp_cut = 1150.0f; res_k = 0.58f;
        } else {                 /* Ice Keel */
            hum_w = 0.26f; pulse_hz = 0.36f; pulse_damp = 8.0f;  lp_cut = 520.0f;  res_k = 0.76f;
        }

        /* Entkoppeltes Hydro-Rauschen mit leichter Mittel-Kopplung */
        float nl = rng_signed(&inst->rng_state);
        float nr = rng_signed(&inst->rng_state);
        float nm = 0.55f * nl + 0.45f * nr;
        float xl = 0.72f * nl + 0.28f * nm;
        float xr = 0.72f * nr + 0.28f * nm;

        float a_b1 = clampf(WH_TWO_PI * (45.0f + 55.0f * timb_n) * inv_sr, 0.0004f, 0.03f);
        float a_b2 = clampf(WH_TWO_PI * 22.0f * inv_sr, 0.0002f, 0.015f);
        inst->bed_l1 = flush_denormal(inst->bed_l1 + a_b1 * (xl - inst->bed_l1));
        inst->bed_l2 = flush_denormal(inst->bed_l2 + a_b2 * (inst->bed_l1 - inst->bed_l2));
        inst->bed_r1 = flush_denormal(inst->bed_r1 + a_b1 * (xr - inst->bed_r1));
        inst->bed_r2 = flush_denormal(inst->bed_r2 + a_b2 * (inst->bed_r1 - inst->bed_r2));

        float sum_l = inst->bed_l2 * hum_w;
        float sum_r = inst->bed_r2 * hum_w;

        /* 6 Strömungs-Resonatoren + sehr dezente Kabel-/Tieftöne */
        for (uint32_t b = 0u; b < WH_RES_BANDS; ++b) {
            wh_band_t* band = &inst->bands[b];
            band->phase_l = wrap01(band->phase_l + band->drift_hz * (0.4f + 1.2f * rate_n) * inv_sr);
            band->phase_r = wrap01(band->phase_r + band->drift_hz * 1.13f * (0.4f + 1.2f * rate_n) * inv_sr);

            float fl = clampf(base_hz * band->freq_mul * (1.0f + 0.14f * sinf(band->phase_l * WH_TWO_PI)), 24.0f, 1800.0f);
            float fr = clampf(base_hz * band->freq_mul * (1.0f + 0.14f * sinf(band->phase_r * WH_TWO_PI)), 24.0f, 1800.0f);

            float flp_l = clampf(WH_TWO_PI * fl * inv_sr, 0.0005f, 0.25f);
            float flp_r = clampf(WH_TWO_PI * fr * inv_sr, 0.0005f, 0.25f);
            float d_damp = clampf(1.0f - band->q * (0.35f + 0.35f * dens_n), 0.20f, 0.85f);

            float hpl = xl - band->lp_l - d_damp * band->bp_l;
            band->bp_l = flush_denormal(band->bp_l + flp_l * hpl);
            band->lp_l = flush_denormal(band->lp_l + flp_l * band->bp_l);

            float hpr = xr - band->lp_r - d_damp * band->bp_r;
            band->bp_r = flush_denormal(band->bp_r + flp_r * hpr);
            band->lp_r = flush_denormal(band->lp_r + flp_r * band->bp_r);

            float w = band->gain * res_k * (0.45f + 0.85f * dens_n);
            sum_l += (band->bp_l * 0.70f + band->lp_l * 0.45f) * w;
            sum_r += (band->bp_r * 0.70f + band->lp_r * 0.45f) * w;
        }

        /* Seltene, ferne Kavitäts-Impulse */
        inst->pulse_accum += (double)(pulse_hz * (0.35f + 1.15f * rate_n) * (0.35f + 0.85f * dens_n)) * (double)inv_sr;
        if (inst->pulse_accum >= 1.0) {
            inst->pulse_accum -= 1.0;
            if (rng_unit(&inst->rng_state) < 0.55f) {
                inst->pulse_env_l = 0.25f + 0.55f * rng_unit(&inst->rng_state);
                inst->pulse_freq_l = base_hz * (1.2f + 3.8f * rng_unit(&inst->rng_state));
            }
            if (rng_unit(&inst->rng_state) < 0.55f) {
                inst->pulse_env_r = 0.25f + 0.55f * rng_unit(&inst->rng_state);
                inst->pulse_freq_r = base_hz * (1.2f + 3.8f * rng_unit(&inst->rng_state));
            }
        }
        inst->pulse_ph_l = wrap01(inst->pulse_ph_l + inst->pulse_freq_l * inv_sr);
        inst->pulse_ph_r = wrap01(inst->pulse_ph_r + inst->pulse_freq_r * inv_sr);
        float pl = sinf(inst->pulse_ph_l * WH_TWO_PI) * inst->pulse_env_l * 0.14f;
        float pr = sinf(inst->pulse_ph_r * WH_TWO_PI) * inst->pulse_env_r * 0.14f;
        inst->pulse_env_l = flush_denormal(inst->pulse_env_l * expf(-pulse_damp * inv_sr));
        inst->pulse_env_r = flush_denormal(inst->pulse_env_r * expf(-pulse_damp * inv_sr));

        float sig_l = sum_l + pl;
        float sig_r = sum_r + pr;

        /* 4-Tap Diffusor + 4.5s Tiefen-Tank */
        float apl = sig_l, apr = sig_r;
        const float ap_g[WH_AP_TAPS] = { 0.50f, 0.46f, 0.42f, 0.38f };
        for (uint32_t t = 0u; t < WH_AP_TAPS; ++t) {
            apl = wh_ap_step(inst->ap_l[t], inst->ap_cap[t], &inst->ap_idx[t], apl, ap_g[t]);
            apr = wh_ap_step(inst->ap_r[t], inst->ap_cap[t], &inst->ap_idx[t], apr, ap_g[t]);
        }

        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->tank_l && inst->tank_r && inst->tank_cap > 64u) {
            uint32_t cap = inst->tank_cap;
            uint32_t dl = (uint32_t)clampf((float)sr * (0.40f + 1.90f * space_n + 0.08f * da), 24.0f, (float)(cap - 8u));
            uint32_t dr = (uint32_t)clampf((float)sr * (0.58f + 2.40f * space_n + 0.08f * db), 24.0f, (float)(cap - 8u));
            float tl = inst->tank_l[(inst->tank_idx + cap - dl) % cap];
            float tr = inst->tank_r[(inst->tank_idx + cap - dr) % cap];
            float damp_a = clampf(WH_TWO_PI * (lp_cut * (0.65f + 0.70f * timb_n) + 80.0f * dc) * inv_sr, 0.002f, 0.18f);
            inst->tank_lp_l = flush_denormal(inst->tank_lp_l + damp_a * (tl - inst->tank_lp_l));
            inst->tank_lp_r = flush_denormal(inst->tank_lp_r + damp_a * (tr - inst->tank_lp_r));
            float fb = clampf(0.28f + 0.44f * space_n, 0.0f, 0.66f);
            inst->tank_l[inst->tank_idx] = tanhf((apl * 0.68f + inst->tank_lp_r * fb) * 0.85f);
            inst->tank_r[inst->tank_idx] = tanhf((apr * 0.68f + inst->tank_lp_l * fb) * 0.85f);
            inst->tank_idx = (inst->tank_idx + 1u) % cap;
            wet_l = inst->tank_lp_l;
            wet_r = inst->tank_lp_r;
        }

        float wet_mix = clampf(0.28f + 0.48f * space_n, 0.0f, 0.76f);
        float ml = (sig_l * 0.68f + apl * 0.32f) * (1.0f - 0.18f * wet_mix) + wet_l * wet_mix;
        float mr = (sig_r * 0.68f + apr * 0.32f) * (1.0f - 0.18f * wet_mix) + wet_r * wet_mix;

        float width = 0.88f + 0.40f * morph_n;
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

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.78f) * 1.45f);
        float yl = tanhf(d2l * gain);
        float yr = tanhf(d2r * gain);

        const float max_slew = 0.22f;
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
    wh_create, wh_destroy, wh_reset, wh_set_sample_rate,
    wh_get_io_spec, wh_get_param_count, wh_get_param_info,
    wh_set_param, wh_get_param, wh_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
