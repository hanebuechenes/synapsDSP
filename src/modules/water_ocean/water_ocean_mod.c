#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef WO_TWO_PI
#define WO_TWO_PI 6.28318530717958647692f
#endif

#define WO_WAVES 4u
#define WO_DLY_SEC 3.2f

typedef enum wo_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_MODE,
    PARAM_MORPH,
    PARAM_BUBBLE_DENSITY,
    PARAM_COUNT
} wo_param_idx_t;

typedef struct wo_wave {
    float phase;
    float rate_hz;
    float asymmetry;
    float pan;
    float prev_env;
} wo_wave_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    wo_wave_t waves[WO_WAVES];
    float rw_tempo;
    float rw_depth;

    float lp1_l, lp2_l, lp3_l;
    float lp1_r, lp2_r, lp3_r;
    float foam_lp_l, foam_lp_r;
    float foam_hp_l, foam_hp_r;

    float* dly_l;
    float* dly_r;
    uint32_t dly_cap;
    uint32_t dly_idx;
    float dly_lp_l, dly_lp_r;

    float dc1_xl, dc1_xr, dc1_yl, dc1_yr;
    float dc2_xl, dc2_xr, dc2_yl, dc2_yr;
    float prev_l, prev_r;
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",        "Base Hz",        "Hz", "Core",   28.0f, 240.0f, 52.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",           "Rate",           "",   "Motion",  0.0f,   1.0f, 0.30f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",         "Timbre",         "",   "Timbre",  0.0f,   1.0f, 0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",          "Space",          "",   "Space",   0.0f,   1.0f, 0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",          "Level",          "",   "Output",  0.0f,   1.0f, 0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "mode",           "Ocean Mode",     "",   "Core",    0.0f,   5.0f, 0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "morph",          "Stereo Morph",   "",   "Space",   0.0f,   1.0f, 0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "bubble_density", "Foam Density",   "",   "Hydro",   0.0f,   1.0f, 0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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

static void wo_alloc_delay(synaps_dsp_instance_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)WO_DLY_SEC) + 64u;
    if (cap < 512u) cap = 512u;
    free(inst->dly_l);
    free(inst->dly_r);
    inst->dly_l = (float*)calloc(cap, sizeof(float));
    inst->dly_r = (float*)calloc(cap, sizeof(float));
    inst->dly_cap = (inst->dly_l && inst->dly_r) ? cap : 0u;
    inst->dly_idx = 0u;
    inst->dly_lp_l = inst->dly_lp_r = 0.0f;
}

static synaps_dsp_status_t wo_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed ^ 0x94D049BB133111EBULL;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->smooth[i] = inst->params[i];

    const float rates[WO_WAVES] = { 0.045f, 0.072f, 0.118f, 0.185f };
    const float asymm[WO_WAVES] = { 0.28f,  0.34f,  0.40f,  0.46f  };
    const float pans[WO_WAVES]  = { -0.45f, 0.45f,  -0.75f, 0.75f  };
    for (uint32_t w = 0u; w < WO_WAVES; ++w) {
        inst->waves[w].phase = rng_unit(&inst->rng_state);
        inst->waves[w].rate_hz = rates[w];
        inst->waves[w].asymmetry = asymm[w];
        inst->waves[w].pan = pans[w];
        inst->waves[w].prev_env = 0.0f;
    }

    inst->rw_tempo = 0.0f;
    inst->rw_depth = 0.0f;
    inst->lp1_l = inst->lp2_l = inst->lp3_l = 0.0f;
    inst->lp1_r = inst->lp2_r = inst->lp3_r = 0.0f;
    inst->foam_lp_l = inst->foam_lp_r = 0.0f;
    inst->foam_hp_l = inst->foam_hp_r = 0.0f;

    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, inst->dly_cap * sizeof(float));
    inst->dly_idx = 0u;
    inst->dly_lp_l = inst->dly_lp_r = 0.0f;

    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->prev_l = inst->prev_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t wo_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    wo_alloc_delay(inst, sr);
    wo_reset(inst, 1337ULL);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void wo_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    free(inst->dly_l);
    free(inst->dly_r);
    free(inst);
}

static synaps_dsp_status_t wo_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    wo_alloc_delay(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t wo_get_param_count(const synaps_dsp_instance_t* inst) { (void)inst; return PARAM_COUNT; }
static synaps_dsp_status_t wo_get_param_info(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    if (!out || idx >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out = g_params[idx];
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t wo_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= PARAM_COUNT || isnan(val) || isinf(val)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(val, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float wo_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (!inst || idx >= PARAM_COUNT) ? 0.0f : inst->params[idx];
}
static void wo_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    (void)inst;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->audio_inputs = 0u;
    out->audio_outputs = 2u;
    out->mod_inputs = 4u;
    out->mod_outputs = 0u;
}

static synaps_dsp_status_t wo_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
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

    float smooth_a = clampf(WO_TWO_PI * 6.0f * inv_sr, 0.0001f, 0.06f);
    float dc1_r = expf(-WO_TWO_PI * 18.0f * inv_sr);
    float dc2_r = expf(-WO_TWO_PI * 6.5f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch * 0.5f), 28.0f, 240.0f);
        float rate_n  = clampf(inst->smooth[PARAM_RATE] + 0.25f * mod_rate, 0.0f, 1.0f);
        float timb_n  = clampf(inst->smooth[PARAM_TIMBRE] + 0.25f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.25f * mod_space, 0.0f, 1.0f);
        float level_n = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float morph_n = clampf(inst->smooth[PARAM_MORPH], 0.0f, 1.0f);
        float foam_n  = clampf(inst->smooth[PARAM_BUBBLE_DENSITY], 0.0f, 1.0f);
        uint32_t mode = (uint32_t)clampf(floorf(inst->smooth[PARAM_MODE] + 0.5f), 0.0f, 5.0f);

        float deep_w = 0.85f, foam_w = 0.45f, cut_base = 420.0f, rate_scale = 0.85f;
        if (mode == 0u) {        /* Swell */
            deep_w = 0.92f; foam_w = 0.28f; cut_base = 340.0f; rate_scale = 0.65f;
        } else if (mode == 1u) { /* Surf */
            deep_w = 0.88f; foam_w = 0.58f; cut_base = 520.0f; rate_scale = 1.00f;
        } else if (mode == 2u) { /* Breaker */
            deep_w = 1.05f; foam_w = 0.82f; cut_base = 690.0f; rate_scale = 1.25f;
        } else if (mode == 3u) { /* Undertow */
            deep_w = 0.96f; foam_w = 0.34f; cut_base = 310.0f; rate_scale = 0.55f;
        } else if (mode == 4u) { /* Cove */
            deep_w = 0.76f; foam_w = 0.46f; cut_base = 460.0f; rate_scale = 0.78f;
        } else {                 /* Open Sea */
            deep_w = 1.00f; foam_w = 0.52f; cut_base = 410.0f; rate_scale = 0.90f;
        }

        /* Langsamer Random-Walk für Dünungs-Tempo & Tiefe */
        inst->rw_tempo = flush_denormal(inst->rw_tempo + (rng_signed(&inst->rng_state) * 0.04f - inst->rw_tempo * 0.35f) * inv_sr);
        inst->rw_depth = flush_denormal(inst->rw_depth + (rng_signed(&inst->rng_state) * 0.25f - inst->rw_depth * 0.50f) * inv_sr);

        float env_l = 0.35f, env_r = 0.35f, foam_env = 0.20f;
        for (uint32_t w = 0u; w < WO_WAVES; ++w) {
            wo_wave_t* wv = &inst->waves[w];
            float hz = clampf(wv->rate_hz * (0.45f + 1.15f * rate_n) * rate_scale * (1.0f + 0.25f * inst->rw_tempo), 0.015f, 0.75f);
            wv->phase = wrap01(wv->phase + hz * inv_sr);
            float ph = wv->phase;
            float a = wv->asymmetry;
            float raw = (ph < a) ? powf(ph / a, 2.2f) : powf(1.0f - (ph - a) / (1.0f - a), 1.65f);
            float w_gain = (w < 2u) ? 0.38f : 0.22f;
            float pan_eff = clampf(wv->pan + 0.25f * morph_n * ((w & 1u) ? 1.0f : -1.0f), -0.95f, 0.95f);
            float ang = (pan_eff * 0.5f + 0.5f) * 1.5707963f;
            float e = raw * w_gain;
            env_l += e * cosf(ang);
            env_r += e * sinf(ang);
            float deriv = fmaxf(0.0f, (raw - wv->prev_env) * sr * 0.18f);
            wv->prev_env = raw;
            foam_env += raw * 0.16f + deriv * 0.38f;
        }
        env_l = clampf(env_l + 0.15f * inst->rw_depth, 0.18f, 1.35f);
        env_r = clampf(env_r - 0.12f * inst->rw_depth, 0.18f, 1.35f);
        foam_env = clampf(foam_env * (0.35f + 0.65f * foam_n), 0.05f, 1.40f);

        float nl = rng_signed(&inst->rng_state);
        float nr = rng_signed(&inst->rng_state);
        float f_scale = clampf(base_hz / 65.0f, 0.5f, 2.4f);

        float a1 = clampf(WO_TWO_PI * cut_base * (0.65f + 0.85f * timb_n) * f_scale * inv_sr, 0.002f, 0.22f);
        float a2 = clampf(WO_TWO_PI * (95.0f + 160.0f * timb_n) * inv_sr, 0.0008f, 0.08f);
        float a3 = clampf(WO_TWO_PI * 38.0f * inv_sr, 0.0003f, 0.03f);

        inst->lp1_l = flush_denormal(inst->lp1_l + a1 * (nl - inst->lp1_l));
        inst->lp2_l = flush_denormal(inst->lp2_l + a2 * (inst->lp1_l - inst->lp2_l));
        inst->lp3_l = flush_denormal(inst->lp3_l + a3 * (inst->lp2_l - inst->lp3_l));

        inst->lp1_r = flush_denormal(inst->lp1_r + a1 * (nr - inst->lp1_r));
        inst->lp2_r = flush_denormal(inst->lp2_r + a2 * (inst->lp1_r - inst->lp2_r));
        inst->lp3_r = flush_denormal(inst->lp3_r + a3 * (inst->lp2_r - inst->lp3_r));

        float deep_l = (inst->lp1_l * 0.55f + inst->lp2_l * 0.75f + inst->lp3_l * 0.45f) * env_l * deep_w;
        float deep_r = (inst->lp1_r * 0.55f + inst->lp2_r * 0.75f + inst->lp3_r * 0.45f) * env_r * deep_w;

        /* Weicher Schaum-/Gischt-Schleier (kein Funken-Hochpass) */
        float fhp_a = clampf(WO_TWO_PI * 520.0f * inv_sr, 0.008f, 0.22f);
        float flp_a = clampf(WO_TWO_PI * (1400.0f + 1900.0f * timb_n) * inv_sr, 0.015f, 0.45f);
        inst->foam_hp_l = flush_denormal(inst->foam_hp_l + fhp_a * (inst->lp1_l - inst->foam_hp_l));
        inst->foam_hp_r = flush_denormal(inst->foam_hp_r + fhp_a * (inst->lp1_r - inst->foam_hp_r));
        float fsrc_l = (nl * 0.35f + (inst->lp1_l - inst->foam_hp_l) * 0.85f);
        float fsrc_r = (nr * 0.35f + (inst->lp1_r - inst->foam_hp_r) * 0.85f);
        inst->foam_lp_l = flush_denormal(inst->foam_lp_l + flp_a * (fsrc_l - inst->foam_lp_l));
        inst->foam_lp_r = flush_denormal(inst->foam_lp_r + flp_a * (fsrc_r - inst->foam_lp_r));

        float sig_l = deep_l + inst->foam_lp_l * foam_env * foam_w * 0.65f;
        float sig_r = deep_r + inst->foam_lp_r * foam_env * foam_w * 0.65f;

        /* Küsten-/Raum-Delay */
        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->dly_l && inst->dly_r && inst->dly_cap > 64u) {
            uint32_t cap = inst->dly_cap;
            uint32_t dl = (uint32_t)clampf((float)sr * (0.22f + 1.15f * space_n), 16.0f, (float)(cap - 8u));
            uint32_t dr = (uint32_t)clampf((float)sr * (0.37f + 1.65f * space_n), 16.0f, (float)(cap - 8u));
            float tl = inst->dly_l[(inst->dly_idx + cap - dl) % cap];
            float tr = inst->dly_r[(inst->dly_idx + cap - dr) % cap];
            float da = clampf(WO_TWO_PI * (620.0f + 1400.0f * timb_n) * inv_sr, 0.005f, 0.25f);
            inst->dly_lp_l = flush_denormal(inst->dly_lp_l + da * (tl - inst->dly_lp_l));
            inst->dly_lp_r = flush_denormal(inst->dly_lp_r + da * (tr - inst->dly_lp_r));
            float fb = clampf(0.14f + 0.36f * space_n, 0.0f, 0.50f);
            inst->dly_l[inst->dly_idx] = tanhf((sig_l + inst->dly_lp_r * fb) * 0.85f);
            inst->dly_r[inst->dly_idx] = tanhf((sig_r + inst->dly_lp_l * fb) * 0.85f);
            inst->dly_idx = (inst->dly_idx + 1u) % cap;
            wet_l = inst->dly_lp_l;
            wet_r = inst->dly_lp_r;
        }

        float wet_mix = clampf(0.14f + 0.48f * space_n, 0.0f, 0.62f);
        float ml = sig_l * (1.0f - 0.18f * wet_mix) + wet_l * wet_mix;
        float mr = sig_r * (1.0f - 0.18f * wet_mix) + wet_r * wet_mix;

        float width = 0.80f + 0.55f * morph_n;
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

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.75f) * 1.15f);
        float yl = tanhf(d2l * gain);
        float yr = tanhf(d2r * gain);

        const float max_slew = 0.14f;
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
    wo_create, wo_destroy, wo_reset, wo_set_sample_rate,
    wo_get_io_spec, wo_get_param_count, wo_get_param_info,
    wo_set_param, wo_get_param, wo_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
