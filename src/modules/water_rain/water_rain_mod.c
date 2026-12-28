#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef WR_TWO_PI
#define WR_TWO_PI 6.28318530717958647692f
#endif

#define WR_DROPS 12u
#define WR_DLY_SEC 1.2f

typedef enum wr_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_MODE,
    PARAM_MORPH,
    PARAM_BUBBLE_DENSITY,
    PARAM_COUNT
} wr_param_idx_t;

typedef struct wr_drop {
    float env;
    float phase;
    float f_start;
    float f_end;
    float pan;
    float decay;
} wr_drop_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    wr_drop_t drops[WR_DROPS];
    double drop_accum;

    float rain_lp1, rain_lp2, rain_hp;
    float canopy_lp_l, canopy_lp_r;
    float lfo_drift;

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
    { 0u, "base_hz",        "Base Hz",        "Hz", "Core",   28.0f, 420.0f, 110.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",           "Rate",           "",   "Motion",  0.0f,   1.0f, 0.45f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",         "Timbre",         "",   "Timbre",  0.0f,   1.0f, 0.55f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",          "Space",          "",   "Space",   0.0f,   1.0f, 0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",          "Level",          "",   "Output",  0.0f,   1.0f, 0.75f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "mode",           "Rain Mode",      "",   "Core",    0.0f,   5.0f, 0.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "morph",          "Stereo Morph",   "",   "Space",   0.0f,   1.0f, 0.55f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "bubble_density", "Drop Density",   "",   "Hydro",   0.0f,   1.0f, 0.65f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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

static void wr_alloc_delay(synaps_dsp_instance_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)WR_DLY_SEC) + 32u;
    if (cap < 256u) cap = 256u;
    free(inst->dly_l);
    free(inst->dly_r);
    inst->dly_l = (float*)calloc(cap, sizeof(float));
    inst->dly_r = (float*)calloc(cap, sizeof(float));
    inst->dly_cap = (inst->dly_l && inst->dly_r) ? cap : 0u;
    inst->dly_idx = 0u;
    inst->dly_lp_l = inst->dly_lp_r = 0.0f;
}

static synaps_dsp_status_t wr_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : 1337ULL;
    inst->rng_state = inst->seed ^ 0xA24BAED4963EE407ULL;
    inst->drop_accum = 0.0;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->smooth[i] = inst->params[i];
    for (uint32_t d = 0u; d < WR_DROPS; ++d) {
        inst->drops[d].env = 0.0f;
        inst->drops[d].phase = rng_unit(&inst->rng_state);
        inst->drops[d].f_start = 900.0f;
        inst->drops[d].f_end = 1500.0f;
        inst->drops[d].pan = rng_signed(&inst->rng_state) * 0.9f;
        inst->drops[d].decay = 65.0f;
    }
    inst->rain_lp1 = inst->rain_lp2 = inst->rain_hp = 0.0f;
    inst->canopy_lp_l = inst->canopy_lp_r = 0.0f;
    inst->lfo_drift = rng_unit(&inst->rng_state);
    if (inst->dly_l && inst->dly_cap > 0u) memset(inst->dly_l, 0, inst->dly_cap * sizeof(float));
    if (inst->dly_r && inst->dly_cap > 0u) memset(inst->dly_r, 0, inst->dly_cap * sizeof(float));
    inst->dly_idx = 0u;
    inst->dly_lp_l = inst->dly_lp_r = 0.0f;
    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->prev_l = inst->prev_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t wr_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    wr_alloc_delay(inst, sr);
    wr_reset(inst, 1337ULL);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void wr_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    free(inst->dly_l);
    free(inst->dly_r);
    free(inst);
}

static synaps_dsp_status_t wr_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    wr_alloc_delay(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t wr_get_param_count(const synaps_dsp_instance_t* inst) { (void)inst; return PARAM_COUNT; }
static synaps_dsp_status_t wr_get_param_info(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    if (!out || idx >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out = g_params[idx];
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t wr_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= PARAM_COUNT || isnan(val) || isinf(val)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(val, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float wr_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (!inst || idx >= PARAM_COUNT) ? 0.0f : inst->params[idx];
}
static void wr_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    (void)inst;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->audio_inputs = 0u;
    out->audio_outputs = 2u;
    out->mod_inputs = 4u;
    out->mod_outputs = 0u;
}

static synaps_dsp_status_t wr_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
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

    float smooth_a = clampf(WR_TWO_PI * 8.0f * inv_sr, 0.0002f, 0.08f);
    float dc1_r = expf(-WR_TWO_PI * 24.0f * inv_sr);
    float dc2_r = expf(-WR_TWO_PI * 8.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch * 0.5f), 28.0f, 420.0f);
        float rate_n  = clampf(inst->smooth[PARAM_RATE] + 0.25f * mod_rate, 0.0f, 1.0f);
        float timb_n  = clampf(inst->smooth[PARAM_TIMBRE] + 0.25f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.25f * mod_space, 0.0f, 1.0f);
        float level_n = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        float morph_n = clampf(inst->smooth[PARAM_MORPH], 0.0f, 1.0f);
        float dens_n  = clampf(inst->smooth[PARAM_BUBBLE_DENSITY], 0.0f, 1.0f);
        uint32_t mode = (uint32_t)clampf(floorf(inst->smooth[PARAM_MODE] + 0.5f), 0.0f, 5.0f);

        float sheet_w = 0.55f, drop_w = 0.48f, canopy_f = 1550.0f, drop_decay_base = 130.0f;
        if (mode == 0u) {        /* Drizzle: feines Nieseln */
            sheet_w = 0.42f; drop_w = 0.52f; canopy_f = 1650.0f; drop_decay_base = 145.0f;
        } else if (mode == 1u) { /* Downpour: dichter Regen ohne Kreischen */
            sheet_w = 0.72f; drop_w = 0.34f; canopy_f = 1950.0f; drop_decay_base = 175.0f;
        } else if (mode == 2u) { /* Roof Canopy: gedämpftes Dach */
            sheet_w = 0.52f; drop_w = 0.58f; canopy_f = 1150.0f; drop_decay_base = 95.0f;
        } else if (mode == 3u) { /* Puddles: einzelne Tropfen */
            sheet_w = 0.34f; drop_w = 0.72f; canopy_f = 1350.0f; drop_decay_base = 72.0f;
        } else if (mode == 4u) { /* Mist: weicher Sprühnebel */
            sheet_w = 0.64f; drop_w = 0.14f; canopy_f = 2250.0f; drop_decay_base = 190.0f;
        } else {                 /* Storm Shower */
            sheet_w = 0.70f; drop_w = 0.45f; canopy_f = 1750.0f; drop_decay_base = 120.0f;
        }

        inst->lfo_drift = wrap01(inst->lfo_drift + (0.02f + 0.09f * rate_n) * inv_sr);
        float drift = sinf(inst->lfo_drift * WR_TWO_PI);

        float n_l = rng_signed(&inst->rng_state);
        float n_r = rng_signed(&inst->rng_state);
        float hp_a = clampf(WR_TWO_PI * 420.0f * inv_sr, 0.008f, 0.25f);
        inst->rain_hp = flush_denormal(inst->rain_hp + hp_a * (0.5f * (n_l + n_r) - inst->rain_hp));

        float cut_l = clampf(canopy_f * (0.65f + 0.55f * timb_n) * (1.0f + 0.14f * drift), 450.0f, 3400.0f);
        float cut_r = clampf(canopy_f * (0.65f + 0.55f * timb_n) * (1.0f - 0.14f * drift), 450.0f, 3400.0f);
        float a_l = clampf(WR_TWO_PI * cut_l * inv_sr, 0.01f, 0.55f);
        float a_r = clampf(WR_TWO_PI * cut_r * inv_sr, 0.01f, 0.55f);
        inst->canopy_lp_l = flush_denormal(inst->canopy_lp_l + a_l * ((n_l - inst->rain_hp * 0.45f) - inst->canopy_lp_l));
        inst->canopy_lp_r = flush_denormal(inst->canopy_lp_r + a_r * ((n_r - inst->rain_hp * 0.45f) - inst->canopy_lp_r));

        float lp2_a = clampf(WR_TWO_PI * 480.0f * inv_sr, 0.006f, 0.22f);
        inst->rain_lp1 = flush_denormal(inst->rain_lp1 + lp2_a * (inst->canopy_lp_l - inst->rain_lp1));
        inst->rain_lp2 = flush_denormal(inst->rain_lp2 + lp2_a * (inst->canopy_lp_r - inst->rain_lp2));

        float dens_scale = 0.45f + 0.55f * dens_n;
        float sheet_l = (inst->canopy_lp_l - inst->rain_lp1 * 0.30f) * sheet_w * dens_scale;
        float sheet_r = (inst->canopy_lp_r - inst->rain_lp2 * 0.30f) * sheet_w * dens_scale;

        /* Tropfen-Aufschlaege: kurz, weich gefiltert, ohne glasigen Chirp */
        double drop_rate = 4.0 + 48.0 * (double)dens_n * (0.30 + 0.75 * (double)rate_n);
        inst->drop_accum += drop_rate * (double)inv_sr;
        while (inst->drop_accum >= 1.0) {
            inst->drop_accum -= 1.0;
            uint32_t slot = (uint32_t)(rng_unit(&inst->rng_state) * (float)WR_DROPS) % WR_DROPS;
            wr_drop_t* d = &inst->drops[slot];
            float pitch_scale = clampf(base_hz / 110.0f, 0.65f, 1.6f);
            d->f_start = (320.0f + 560.0f * rng_unit(&inst->rng_state)) * pitch_scale;
            d->f_end   = d->f_start * (1.04f + 0.14f * rng_unit(&inst->rng_state));
            d->decay   = drop_decay_base * (0.75f + 0.65f * rng_unit(&inst->rng_state));
            d->pan     = rng_signed(&inst->rng_state) * (0.65f + 0.33f * morph_n);
            d->env     = 0.25f + 0.55f * rng_unit(&inst->rng_state);
            d->phase   = rng_unit(&inst->rng_state);
        }

        float dl = 0.0f, dr = 0.0f;
        for (uint32_t k = 0u; k < WR_DROPS; ++k) {
            wr_drop_t* d = &inst->drops[k];
            if (d->env <= 1e-4f) continue;
            d->f_start += (d->f_end - d->f_start) * (12.0f * inv_sr);
            d->phase = wrap01(d->phase + d->f_start * inv_sr);
            float s = sinf(d->phase * WR_TWO_PI) * d->env * 0.11f;
            d->env = flush_denormal(d->env * expf(-d->decay * inv_sr));
            float ang = (d->pan * 0.5f + 0.5f) * 1.5707963f;
            dl += s * cosf(ang);
            dr += s * sinf(ang);
        }

        float sig_l = sheet_l + dl * drop_w;
        float sig_r = sheet_r + dr * drop_w;

        /* Kurze Dach-/Pfützen-Reflexionen + Stereo-Delay */
        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->dly_l && inst->dly_r && inst->dly_cap > 32u) {
            uint32_t cap = inst->dly_cap;
            uint32_t il = (inst->dly_idx + cap - (uint32_t)(sr * (0.025 + 0.14 * space_n))) % cap;
            uint32_t ir = (inst->dly_idx + cap - (uint32_t)(sr * (0.041 + 0.21 * space_n))) % cap;
            float tl = inst->dly_l[il];
            float tr = inst->dly_r[ir];
            float da = clampf(WR_TWO_PI * (1400.0f + 2200.0f * timb_n) * inv_sr, 0.01f, 0.45f);
            inst->dly_lp_l = flush_denormal(inst->dly_lp_l + da * (tl - inst->dly_lp_l));
            inst->dly_lp_r = flush_denormal(inst->dly_lp_r + da * (tr - inst->dly_lp_r));
            float fb = clampf(0.05f + 0.18f * space_n, 0.0f, 0.25f);
            inst->dly_l[inst->dly_idx] = tanhf((sig_l + inst->dly_lp_r * fb) * 0.85f);
            inst->dly_r[inst->dly_idx] = tanhf((sig_r + inst->dly_lp_l * fb) * 0.85f);
            inst->dly_idx = (inst->dly_idx + 1u) % cap;
            wet_l = inst->dly_lp_l;
            wet_r = inst->dly_lp_r;
        }

        float wet_mix = clampf(0.08f + 0.36f * space_n, 0.0f, 0.44f);
        float ml = sig_l * (1.0f - 0.15f * wet_mix) + wet_l * wet_mix;
        float mr = sig_r * (1.0f - 0.15f * wet_mix) + wet_r * wet_mix;

        float width = 1.05f + 0.45f * morph_n;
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
    wr_create, wr_destroy, wr_reset, wr_set_sample_rate,
    wr_get_io_spec, wr_get_param_count, wr_get_param_info,
    wr_set_param, wr_get_param, wr_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
