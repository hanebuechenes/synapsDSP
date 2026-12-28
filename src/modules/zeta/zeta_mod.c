#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef Z_TWO_PI
#define Z_TWO_PI 6.28318530717958647692f
#endif

#define Z_ZEROS 8u
#define Z_TANK_SEC 4.5f
#define Z_AP_TAPS 4u
#define Z_DEFAULT_SEED 1337ULL

typedef enum zeta_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_MODE,
    PARAM_MORPH,
    PARAM_ZEROS_DENSITY,
    PARAM_COUNT
} zeta_param_idx_t;

typedef struct zeta_zero_voice {
    float phase_l;
    float phase_r;
    float ratio;
    float drift_ph;
    float drift_hz;
    float amp;
} zeta_zero_voice_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    zeta_zero_voice_t zeros[Z_ZEROS];
    float crit_lfo;
    float sub_phase;
    float zeta_lp, zeta_hp;
    float lfo_a, lfo_b;

    float* tank_l;
    float* tank_r;
    uint32_t tank_cap;
    uint32_t tank_idx;
    float tank_lp_l, tank_lp_r;

    float* ap_l[Z_AP_TAPS];
    float* ap_r[Z_AP_TAPS];
    uint32_t ap_cap[Z_AP_TAPS];
    uint32_t ap_idx[Z_AP_TAPS];

    float dc1_xl, dc1_xr, dc1_yl, dc1_yr;
    float dc2_xl, dc2_xr, dc2_yl, dc2_yr;
    float prev_l, prev_r;
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",       "Base Hz",       "Hz", "Core",   36.0f, 240.0f, 65.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",          "Rate",          "",   "Motion",  0.0f,   1.0f, 0.32f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",        "Timbre",        "",   "Timbre",  0.0f,   1.0f, 0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",         "Space",         "",   "Space",   0.0f,   1.0f, 0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",         "Level",         "",   "Output",  0.0f,   1.0f, 0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "mode",          "Zeta Mode",     "",   "Core",    0.0f,   5.0f, 0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "morph",         "Stereo Morph",  "",   "Space",   0.0f,   1.0f, 0.68f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "zeros_density", "Zeros Density", "",   "Zeta",    0.0f,   1.0f, 0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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

static void z_free_space(synaps_dsp_instance_t* inst) {
    free(inst->tank_l);
    free(inst->tank_r);
    inst->tank_l = inst->tank_r = NULL;
    inst->tank_cap = 0u;
    for (uint32_t t = 0u; t < Z_AP_TAPS; ++t) {
        free(inst->ap_l[t]);
        free(inst->ap_r[t]);
        inst->ap_l[t] = inst->ap_r[t] = NULL;
        inst->ap_cap[t] = 0u;
        inst->ap_idx[t] = 0u;
    }
}

static void z_alloc_space(synaps_dsp_instance_t* inst, double sr) {
    z_free_space(inst);
    uint32_t tcap = (uint32_t)(sr * (double)Z_TANK_SEC) + 64u;
    if (tcap < 512u) tcap = 512u;
    inst->tank_l = (float*)calloc(tcap, sizeof(float));
    inst->tank_r = (float*)calloc(tcap, sizeof(float));
    inst->tank_cap = (inst->tank_l && inst->tank_r) ? tcap : 0u;
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    const float ms_l[Z_AP_TAPS] = { 15.7f, 27.1f, 43.3f, 71.9f };
    const float ms_r[Z_AP_TAPS] = { 21.1f, 35.9f, 56.9f, 85.3f };
    for (uint32_t t = 0u; t < Z_AP_TAPS; ++t) {
        uint32_t cl = (uint32_t)(sr * (double)ms_l[t] * 0.001) + 8u;
        uint32_t cr = (uint32_t)(sr * (double)ms_r[t] * 0.001) + 8u;
        if (cl < 32u) cl = 32u;
        if (cr < 32u) cr = 32u;
        inst->ap_l[t] = (float*)calloc(cl, sizeof(float));
        inst->ap_r[t] = (float*)calloc(cr, sizeof(float));
        inst->ap_cap[t] = (inst->ap_l[t] && inst->ap_r[t]) ? ((cl < cr) ? cl : cr) : 0u;
        inst->ap_idx[t] = 0u;
    }
}

static synaps_dsp_status_t z_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : Z_DEFAULT_SEED;
    inst->rng_state = inst->seed ^ 0x517CC1B727220A95ULL;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->smooth[i] = inst->params[i];

    /* Erste nicht-triviale Zeta-Nullstellen-Verhaeltnisse (normiert auf gamma_1 ~ 14.1347) */
    const float ratios[Z_ZEROS] = { 1.000f, 1.486f, 1.771f, 2.164f, 2.345f, 2.742f, 3.046f, 3.314f };
    for (uint32_t k = 0u; k < Z_ZEROS; ++k) {
        zeta_zero_voice_t* z = &inst->zeros[k];
        z->phase_l = rng_unit(&inst->rng_state);
        z->phase_r = wrap01(z->phase_l + 0.04f * (float)(k + 1u));
        z->ratio = ratios[k];
        z->drift_ph = rng_unit(&inst->rng_state);
        z->drift_hz = 0.012f + 0.024f * rng_unit(&inst->rng_state);
        z->amp = 1.0f / powf((float)(k + 1u), 0.55f);
    }

    inst->crit_lfo = rng_unit(&inst->rng_state);
    inst->sub_phase = rng_unit(&inst->rng_state);
    inst->zeta_lp = inst->zeta_hp = 0.0f;
    inst->lfo_a = rng_unit(&inst->rng_state);
    inst->lfo_b = rng_unit(&inst->rng_state);

    if (inst->tank_l && inst->tank_cap > 0u) memset(inst->tank_l, 0, inst->tank_cap * sizeof(float));
    if (inst->tank_r && inst->tank_cap > 0u) memset(inst->tank_r, 0, inst->tank_cap * sizeof(float));
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    for (uint32_t t = 0u; t < Z_AP_TAPS; ++t) {
        if (inst->ap_l[t] && inst->ap_cap[t] > 0u) memset(inst->ap_l[t], 0, inst->ap_cap[t] * sizeof(float));
        if (inst->ap_r[t] && inst->ap_cap[t] > 0u) memset(inst->ap_r[t], 0, inst->ap_cap[t] * sizeof(float));
        inst->ap_idx[t] = 0u;
    }

    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->prev_l = inst->prev_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t z_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    z_alloc_space(inst, sr);
    z_reset(inst, Z_DEFAULT_SEED);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void z_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    z_free_space(inst);
    free(inst);
}

static synaps_dsp_status_t z_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    z_alloc_space(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t z_get_param_count(const synaps_dsp_instance_t* inst) { (void)inst; return PARAM_COUNT; }
static synaps_dsp_status_t z_get_param_info(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    if (!out || idx >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out = g_params[idx];
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t z_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= PARAM_COUNT || isnan(val) || isinf(val)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(val, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float z_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (!inst || idx >= PARAM_COUNT) ? 0.0f : inst->params[idx];
}
static void z_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    (void)inst;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->audio_inputs = 0u;
    out->audio_outputs = 2u;
    out->mod_inputs = 4u;
    out->mod_outputs = 0u;
}

static inline float z_ap_step(float* buf, uint32_t cap, uint32_t* idx, float x, float g) {
    if (!buf || cap < 4u) return x;
    uint32_t i = *idx;
    float d = buf[i];
    float v = x + g * d;
    buf[i] = flush_denormal(v);
    *idx = (i + 1u) % cap;
    return flush_denormal(d - g * v);
}

static synaps_dsp_status_t z_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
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

    float smooth_a = clampf(Z_TWO_PI * 1.4f * inv_sr, 0.00003f, 0.02f);
    float dc1_r = expf(-Z_TWO_PI * 14.0f * inv_sr);
    float dc2_r = expf(-Z_TWO_PI * 5.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;

        inst->lfo_a = wrap01(inst->lfo_a + 0.009f * inv_sr);
        inst->lfo_b = wrap01(inst->lfo_b + 0.014f * inv_sr);
        float da = sinf(inst->lfo_a * Z_TWO_PI);
        float db = sinf(inst->lfo_b * Z_TWO_PI);

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch * 0.65f), 36.0f, 240.0f);
        float rate_n  = clampf(inst->smooth[PARAM_RATE] + 0.2f * mod_rate, 0.0f, 1.0f);
        float timb_n  = clampf(inst->smooth[PARAM_TIMBRE] + 0.2f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.2f * mod_space, 0.0f, 1.0f);
        float level_n = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        uint32_t mode = (uint32_t)clampf(floorf(inst->smooth[PARAM_MODE] + 0.5f), 0.0f, 5.0f);
        float morph_n = clampf(inst->smooth[PARAM_MORPH], 0.0f, 1.0f);
        float dens_n  = clampf(inst->smooth[PARAM_ZEROS_DENSITY], 0.0f, 1.0f);

        float harm_spread = 1.0f, sub_mix = 0.24f, noise_mix = 0.04f, tank_fb = 0.36f, mode_gain = 0.85f;
        if (mode == 0u) {        /* Critical Line */
            harm_spread = 1.00f; sub_mix = 0.26f; noise_mix = 0.04f; tank_fb = 0.38f; mode_gain = 0.84f;
        } else if (mode == 1u) { /* Euler Drone */
            harm_spread = 0.72f; sub_mix = 0.36f; noise_mix = 0.02f; tank_fb = 0.44f; mode_gain = 0.88f;
        } else if (mode == 2u) { /* Prime Lattice */
            harm_spread = 1.18f; sub_mix = 0.22f; noise_mix = 0.05f; tank_fb = 0.30f; mode_gain = 0.82f;
        } else if (mode == 3u) { /* Riemann Fog */
            harm_spread = 0.92f; sub_mix = 0.24f; noise_mix = 0.09f; tank_fb = 0.48f; mode_gain = 0.78f;
        } else if (mode == 4u) { /* Pole Pulse */
            harm_spread = 1.12f; sub_mix = 0.30f; noise_mix = 0.04f; tank_fb = 0.26f; mode_gain = 0.84f;
        } else {                 /* Spectral Abyss */
            harm_spread = 0.60f; sub_mix = 0.40f; noise_mix = 0.03f; tank_fb = 0.50f; mode_gain = 0.86f;
        }

        inst->crit_lfo = wrap01(inst->crit_lfo + (0.04f + 0.65f * rate_n) * inv_sr);
        float crit = sinf(inst->crit_lfo * Z_TWO_PI);

        inst->sub_phase = wrap01(inst->sub_phase + (base_hz * 0.5f) * inv_sr);
        float sub = sinf(inst->sub_phase * Z_TWO_PI) * sub_mix;

        float zl = 0.0f, zr = 0.0f;
        uint32_t active_zeros = 2u + (uint32_t)(dens_n * (float)(Z_ZEROS - 2u) + 0.5f);
        for (uint32_t k = 0u; k < Z_ZEROS; ++k) {
            zeta_zero_voice_t* z = &inst->zeros[k];
            z->drift_ph = wrap01(z->drift_ph + z->drift_hz * (0.35f + 1.4f * rate_n) * inv_sr);
            float d = sinf(z->drift_ph * Z_TWO_PI);
            float f = clampf(base_hz * z->ratio * harm_spread * (1.0f + 0.03f * d * timb_n), 28.0f, 3200.0f);
            float det = 0.0012f * (float)(k + 1u) * (0.3f + 0.9f * morph_n);
            z->phase_l = wrap01(z->phase_l + f * (1.0f - det) * inv_sr);
            z->phase_r = wrap01(z->phase_r + f * (1.0f + det) * inv_sr);
            float gate = (k < active_zeros) ? 1.0f : 0.15f;
            float w = z->amp * gate * (0.45f + 0.75f * timb_n) * 0.22f;
            zl += sinf(z->phase_l * Z_TWO_PI) * w;
            zr += sinf(z->phase_r * Z_TWO_PI) * w;
        }

        float nz = rng_signed(&inst->rng_state);
        float lp_a = clampf(Z_TWO_PI * (160.0f + 680.0f * timb_n) * inv_sr, 0.0015f, 0.16f);
        float hp_a = clampf(Z_TWO_PI * 65.0f * inv_sr, 0.0005f, 0.08f);
        inst->zeta_lp = flush_denormal(inst->zeta_lp + lp_a * (nz - inst->zeta_lp));
        inst->zeta_hp = flush_denormal(inst->zeta_hp + hp_a * (inst->zeta_lp - inst->zeta_hp));
        float znoise = (inst->zeta_lp - inst->zeta_hp) * noise_mix;

        float core_l = tanhf((zl + sub * 0.90f + znoise) * (0.92f + 0.38f * timb_n)) * (0.86f + 0.07f * crit);
        float core_r = tanhf((zr + sub * 0.90f + znoise) * (0.92f + 0.38f * timb_n)) * (0.86f - 0.07f * crit);

        float apl = core_l, apr = core_r;
        const float ap_g[Z_AP_TAPS] = { 0.50f, 0.46f, 0.42f, 0.38f };
        for (uint32_t t = 0u; t < Z_AP_TAPS; ++t) {
            apl = z_ap_step(inst->ap_l[t], inst->ap_cap[t], &inst->ap_idx[t], apl, ap_g[t]);
            apr = z_ap_step(inst->ap_r[t], inst->ap_cap[t], &inst->ap_idx[t], apr, ap_g[t]);
        }

        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->tank_l && inst->tank_r && inst->tank_cap > 64u) {
            uint32_t cap = inst->tank_cap;
            uint32_t dl = (uint32_t)clampf((float)sr * (0.35f + 1.85f * space_n + 0.06f * da), 24.0f, (float)(cap - 8u));
            uint32_t dr = (uint32_t)clampf((float)sr * (0.52f + 2.25f * space_n + 0.06f * db), 24.0f, (float)(cap - 8u));
            float tl = inst->tank_l[(inst->tank_idx + cap - dl) % cap];
            float tr = inst->tank_r[(inst->tank_idx + cap - dr) % cap];
            float damp_a = clampf(Z_TWO_PI * (780.0f + 1300.0f * timb_n) * inv_sr, 0.004f, 0.25f);
            inst->tank_lp_l = flush_denormal(inst->tank_lp_l + damp_a * (tl - inst->tank_lp_l));
            inst->tank_lp_r = flush_denormal(inst->tank_lp_r + damp_a * (tr - inst->tank_lp_r));
            float fb = clampf(tank_fb * (0.55f + 0.65f * space_n), 0.0f, 0.66f);
            inst->tank_l[inst->tank_idx] = tanhf((apl * 0.68f + inst->tank_lp_r * fb) * 0.85f);
            inst->tank_r[inst->tank_idx] = tanhf((apr * 0.68f + inst->tank_lp_l * fb) * 0.85f);
            inst->tank_idx = (inst->tank_idx + 1u) % cap;
            wet_l = inst->tank_lp_l;
            wet_r = inst->tank_lp_r;
        }

        float wet_mix = clampf(0.24f + 0.50f * space_n, 0.0f, 0.74f);
        float ml = (core_l * 0.68f + apl * 0.32f) * (1.0f - 0.18f * wet_mix) + wet_l * wet_mix;
        float mr = (core_r * 0.68f + apr * 0.32f) * (1.0f - 0.18f * wet_mix) + wet_r * wet_mix;

        float width = 0.62f + 0.36f * morph_n;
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

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.78f) * 0.82f * mode_gain);
        float yl = tanhf(d2l * gain);
        float yr = tanhf(d2r * gain);

        const float max_slew = 0.25f;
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
    z_create, z_destroy, z_reset, z_set_sample_rate,
    z_get_io_spec, z_get_param_count, z_get_param_info,
    z_set_param, z_get_param, z_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
