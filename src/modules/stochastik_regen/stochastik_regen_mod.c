#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef SR_TWO_PI
#define SR_TWO_PI 6.28318530717958647692f
#endif

#define SR_DROPS 16u
#define SR_TANK_SEC 4.5f
#define SR_AP_TAPS 4u
#define SR_DEFAULT_SEED 1337ULL

typedef enum sr_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_RATE,
    PARAM_TIMBRE,
    PARAM_SPACE,
    PARAM_LEVEL,
    PARAM_MODE,
    PARAM_MORPH,
    PARAM_DROP_DENSITY,
    PARAM_COUNT
} sr_param_idx_t;

typedef struct sr_drop {
    float env;
    float decay;
    float phase;
    float freq;
    float pan_l;
    float pan_r;
} sr_drop_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    sr_drop_t drops[SR_DROPS];
    uint32_t drop_cursor;
    double drop_accum;

    float sub_phase;
    float bed_lp_l, bed_lp_r;
    float bed_hp_l, bed_hp_r;
    float lfo_a, lfo_b;

    float* tank_l;
    float* tank_r;
    uint32_t tank_cap;
    uint32_t tank_idx;
    float tank_lp_l, tank_lp_r;

    float* ap_l[SR_AP_TAPS];
    float* ap_r[SR_AP_TAPS];
    uint32_t ap_cap[SR_AP_TAPS];
    uint32_t ap_idx[SR_AP_TAPS];

    float dc1_xl, dc1_xr, dc1_yl, dc1_yr;
    float dc2_xl, dc2_xr, dc2_yl, dc2_yr;
    float prev_l, prev_r;
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    { 0u, "base_hz",      "Base Hz",      "Hz", "Core",   36.0f, 240.0f, 65.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "rate",         "Rate",         "",   "Motion",  0.0f,   1.0f, 0.40f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "timbre",       "Timbre",       "",   "Timbre",  0.0f,   1.0f, 0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "space",        "Space",        "",   "Space",   0.0f,   1.0f, 0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",        "Level",        "",   "Output",  0.0f,   1.0f, 0.75f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "mode",         "Rain Mode",    "",   "Core",    0.0f,   5.0f, 0.0f,  1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "morph",        "Stereo Morph", "",   "Space",   0.0f,   1.0f, 0.65f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "drop_density", "Drop Density", "",   "Rain",    0.0f,   1.0f, 0.55f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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

static void sr_free_space(synaps_dsp_instance_t* inst) {
    free(inst->tank_l);
    free(inst->tank_r);
    inst->tank_l = inst->tank_r = NULL;
    inst->tank_cap = 0u;
    for (uint32_t t = 0u; t < SR_AP_TAPS; ++t) {
        free(inst->ap_l[t]);
        free(inst->ap_r[t]);
        inst->ap_l[t] = inst->ap_r[t] = NULL;
        inst->ap_cap[t] = 0u;
        inst->ap_idx[t] = 0u;
    }
}

static void sr_alloc_space(synaps_dsp_instance_t* inst, double sr) {
    sr_free_space(inst);
    uint32_t tcap = (uint32_t)(sr * (double)SR_TANK_SEC) + 64u;
    if (tcap < 512u) tcap = 512u;
    inst->tank_l = (float*)calloc(tcap, sizeof(float));
    inst->tank_r = (float*)calloc(tcap, sizeof(float));
    inst->tank_cap = (inst->tank_l && inst->tank_r) ? tcap : 0u;
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    const float ms_l[SR_AP_TAPS] = { 13.7f, 24.1f, 39.7f, 67.3f };
    const float ms_r[SR_AP_TAPS] = { 19.1f, 31.3f, 52.1f, 79.7f };
    for (uint32_t t = 0u; t < SR_AP_TAPS; ++t) {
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

static synaps_dsp_status_t sr_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : SR_DEFAULT_SEED;
    inst->rng_state = inst->seed ^ 0xD6E8FEB86659FD93ULL;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->smooth[i] = inst->params[i];

    memset(inst->drops, 0, sizeof(inst->drops));
    inst->drop_cursor = 0u;
    inst->drop_accum = 0.0;

    inst->sub_phase = rng_unit(&inst->rng_state);
    inst->bed_lp_l = inst->bed_lp_r = 0.0f;
    inst->bed_hp_l = inst->bed_hp_r = 0.0f;
    inst->lfo_a = rng_unit(&inst->rng_state);
    inst->lfo_b = rng_unit(&inst->rng_state);

    if (inst->tank_l && inst->tank_cap > 0u) memset(inst->tank_l, 0, inst->tank_cap * sizeof(float));
    if (inst->tank_r && inst->tank_cap > 0u) memset(inst->tank_r, 0, inst->tank_cap * sizeof(float));
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    for (uint32_t t = 0u; t < SR_AP_TAPS; ++t) {
        if (inst->ap_l[t] && inst->ap_cap[t] > 0u) memset(inst->ap_l[t], 0, inst->ap_cap[t] * sizeof(float));
        if (inst->ap_r[t] && inst->ap_cap[t] > 0u) memset(inst->ap_r[t], 0, inst->ap_cap[t] * sizeof(float));
        inst->ap_idx[t] = 0u;
    }

    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->prev_l = inst->prev_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t sr_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    sr_alloc_space(inst, sr);
    sr_reset(inst, SR_DEFAULT_SEED);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void sr_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    sr_free_space(inst);
    free(inst);
}

static synaps_dsp_status_t sr_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    sr_alloc_space(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t sr_get_param_count(const synaps_dsp_instance_t* inst) { (void)inst; return PARAM_COUNT; }
static synaps_dsp_status_t sr_get_param_info(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    if (!out || idx >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out = g_params[idx];
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t sr_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= PARAM_COUNT || isnan(val) || isinf(val)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(val, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float sr_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (!inst || idx >= PARAM_COUNT) ? 0.0f : inst->params[idx];
}
static void sr_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    (void)inst;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->audio_inputs = 0u;
    out->audio_outputs = 2u;
    out->mod_inputs = 4u;
    out->mod_outputs = 0u;
}

static inline float sr_ap_step(float* buf, uint32_t cap, uint32_t* idx, float x, float g) {
    if (!buf || cap < 4u) return x;
    uint32_t i = *idx;
    float d = buf[i];
    float v = x + g * d;
    buf[i] = flush_denormal(v);
    *idx = (i + 1u) % cap;
    return flush_denormal(d - g * v);
}

static synaps_dsp_status_t sr_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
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

    float smooth_a = clampf(SR_TWO_PI * 1.4f * inv_sr, 0.00003f, 0.02f);
    float dc1_r = expf(-SR_TWO_PI * 14.0f * inv_sr);
    float dc2_r = expf(-SR_TWO_PI * 5.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;

        inst->lfo_a = wrap01(inst->lfo_a + 0.011f * inv_sr);
        inst->lfo_b = wrap01(inst->lfo_b + 0.017f * inv_sr);
        float da = sinf(inst->lfo_a * SR_TWO_PI);
        float db = sinf(inst->lfo_b * SR_TWO_PI);

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, mod_pitch * 0.6f), 36.0f, 240.0f);
        float rate_n  = clampf(inst->smooth[PARAM_RATE] + 0.2f * mod_rate, 0.0f, 1.0f);
        float timb_n  = clampf(inst->smooth[PARAM_TIMBRE] + 0.2f * mod_timb, 0.0f, 1.0f);
        float space_n = clampf(inst->smooth[PARAM_SPACE] + 0.2f * mod_space, 0.0f, 1.0f);
        float level_n = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);
        uint32_t mode = (uint32_t)clampf(floorf(inst->smooth[PARAM_MODE] + 0.5f), 0.0f, 5.0f);
        float morph_n = clampf(inst->smooth[PARAM_MORPH], 0.0f, 1.0f);
        float dens_n  = clampf(inst->smooth[PARAM_DROP_DENSITY], 0.0f, 1.0f);

        float drop_rate = 9.0f, bed_mix = 0.05f, lp_hz = 520.0f, hp_hz = 120.0f, tank_fb = 0.24f, gust_hz = 0.18f, sub_mix = 0.28f;
        if (mode == 0u) {        /* Drizzle */
            drop_rate = 6.0f;  bed_mix = 0.03f; lp_hz = 540.0f; hp_hz = 140.0f; tank_fb = 0.24f; gust_hz = 0.14f; sub_mix = 0.26f;
        } else if (mode == 1u) { /* Downpour */
            drop_rate = 18.0f; bed_mix = 0.08f; lp_hz = 680.0f; hp_hz = 85.0f;  tank_fb = 0.18f; gust_hz = 0.26f; sub_mix = 0.36f;
        } else if (mode == 2u) { /* Canopy Mist */
            drop_rate = 9.5f;  bed_mix = 0.05f; lp_hz = 460.0f; hp_hz = 160.0f; tank_fb = 0.28f; gust_hz = 0.16f; sub_mix = 0.30f;
        } else if (mode == 3u) { /* Tin Roof */
            drop_rate = 12.0f; bed_mix = 0.03f; lp_hz = 920.0f; hp_hz = 220.0f; tank_fb = 0.15f; gust_hz = 0.32f; sub_mix = 0.20f;
        } else if (mode == 4u) { /* Distant Squall */
            drop_rate = 11.5f; bed_mix = 0.06f; lp_hz = 580.0f; hp_hz = 95.0f;  tank_fb = 0.26f; gust_hz = 0.12f; sub_mix = 0.38f;
        } else {                 /* Flood Drain */
            drop_rate = 6.5f;  bed_mix = 0.07f; lp_hz = 340.0f; hp_hz = 65.0f;  tank_fb = 0.22f; gust_hz = 0.20f; sub_mix = 0.44f;
        }

        /* Makro-Pulsieren (Schauerboeen + Cluster-Gates) */
        float gust_ph = wrap01(inst->lfo_a * (14.0f + 35.0f * gust_hz * (0.4f + 1.6f * rate_n)));
        float swell_ph = wrap01(inst->lfo_b * (6.0f + 18.0f * gust_hz));
        float gust_env = 0.5f + 0.5f * sinf(gust_ph * SR_TWO_PI);
        float swell_env = 0.5f + 0.5f * sinf(swell_ph * SR_TWO_PI);
        float pulse_gate = powf(0.06f + 0.94f * gust_env, 2.2f) * (0.28f + 0.72f * swell_env);

        /* Tiefes Basis-Fundament mit Stereo-Drift (verhindert Dual-Mono-Flachheit) */
        inst->sub_phase = wrap01(inst->sub_phase + (base_hz * (0.5f + 0.03f * da)) * inv_sr);
        float sub_env = powf(0.35f + 0.65f * swell_env, 1.35f);
        float sub_l = (sinf(inst->sub_phase * SR_TWO_PI) * 0.72f + sinf(inst->sub_phase * SR_TWO_PI * 2.0f) * 0.28f)
                    * sub_mix * sub_env * (0.86f + 0.14f * da);
        float sub_r = (sinf((inst->sub_phase + 0.06f * morph_n) * SR_TWO_PI) * 0.72f
                    + sinf((inst->sub_phase + 0.11f * morph_n) * SR_TWO_PI * 2.0f) * 0.28f)
                    * sub_mix * sub_env * (0.86f + 0.14f * db);

        /* Poisson-Tropfen-Trigger mit Böen-Modulation */
        float lam = drop_rate * (0.25f + 1.75f * rate_n) * (0.20f + 1.25f * dens_n) * (0.25f + 1.55f * pulse_gate);
        inst->drop_accum += (double)lam * (double)inv_sr;
        while (inst->drop_accum >= 1.0) {
            inst->drop_accum -= 1.0;
            sr_drop_t* d = &inst->drops[inst->drop_cursor];
            inst->drop_cursor = (inst->drop_cursor + 1u) % SR_DROPS;
            float pan = rng_signed(&inst->rng_state) * (0.42f + 0.44f * morph_n);
            d->pan_l = 0.5f * (1.0f - pan);
            d->pan_r = 0.5f * (1.0f + pan);
            d->env = (0.35f + 0.55f * rng_unit(&inst->rng_state)) * (0.55f + 0.65f * gust_env);
            d->decay = 24.0f + 88.0f * rng_unit(&inst->rng_state);
            d->freq = base_hz * (1.25f + 5.8f * powf(rng_unit(&inst->rng_state), 1.6f)) * (0.55f + 0.65f * timb_n);
            d->phase = rng_unit(&inst->rng_state);
        }

        float dl_sum = 0.0f, dr_sum = 0.0f;
        for (uint32_t k = 0u; k < SR_DROPS; ++k) {
            sr_drop_t* d = &inst->drops[k];
            if (d->env < 1e-5f) continue;
            d->phase = wrap01(d->phase + d->freq * inv_sr);
            float body = sinf(d->phase * SR_TWO_PI) * 0.72f + sinf(d->phase * SR_TWO_PI * 1.5f) * 0.28f;
            float s = body * d->env * 0.22f;
            dl_sum += s * d->pan_l;
            dr_sum += s * d->pan_r;
            d->env = flush_denormal(d->env * expf(-d->decay * inv_sr));
        }

        /* Dunkles, gepulstes Regen-Bett */
        float nl = rng_signed(&inst->rng_state);
        float nr = rng_signed(&inst->rng_state);
        float lp_a = clampf(SR_TWO_PI * (lp_hz * (0.45f + 0.55f * timb_n)) * inv_sr, 0.0012f, 0.16f);
        float hp_a = clampf(SR_TWO_PI * hp_hz * inv_sr, 0.0006f, 0.08f);
        inst->bed_lp_l = flush_denormal(inst->bed_lp_l + lp_a * (nl - inst->bed_lp_l));
        inst->bed_lp_r = flush_denormal(inst->bed_lp_r + lp_a * (nr - inst->bed_lp_r));
        inst->bed_hp_l = flush_denormal(inst->bed_hp_l + hp_a * (inst->bed_lp_l - inst->bed_hp_l));
        inst->bed_hp_r = flush_denormal(inst->bed_hp_r + hp_a * (inst->bed_lp_r - inst->bed_hp_r));

        float bed_gate = 0.08f + 0.92f * pulse_gate;
        float sig_l = sub_l + dl_sum + (inst->bed_lp_l - inst->bed_hp_l) * bed_mix * bed_gate * (0.45f + 0.55f * dens_n);
        float sig_r = sub_r + dr_sum + (inst->bed_lp_r - inst->bed_hp_r) * bed_mix * bed_gate * (0.45f + 0.55f * dens_n);

        /* 4-Tap Diffusor + 4.5s Stereo-Tank */
        float apl = sig_l, apr = sig_r;
        const float ap_g[SR_AP_TAPS] = { 0.48f, 0.44f, 0.40f, 0.36f };
        for (uint32_t t = 0u; t < SR_AP_TAPS; ++t) {
            apl = sr_ap_step(inst->ap_l[t], inst->ap_cap[t], &inst->ap_idx[t], apl, ap_g[t]);
            apr = sr_ap_step(inst->ap_r[t], inst->ap_cap[t], &inst->ap_idx[t], apr, ap_g[t]);
        }

        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->tank_l && inst->tank_r && inst->tank_cap > 64u) {
            uint32_t cap = inst->tank_cap;
            uint32_t dl = (uint32_t)clampf((float)sr * (0.30f + 1.80f * space_n + 0.06f * da), 24.0f, (float)(cap - 8u));
            uint32_t dr = (uint32_t)clampf((float)sr * (0.48f + 2.20f * space_n + 0.06f * db), 24.0f, (float)(cap - 8u));
            float tl = inst->tank_l[(inst->tank_idx + cap - dl) % cap];
            float tr = inst->tank_r[(inst->tank_idx + cap - dr) % cap];
            float damp_a = clampf(SR_TWO_PI * (lp_hz * 0.7f) * inv_sr, 0.003f, 0.25f);
            inst->tank_lp_l = flush_denormal(inst->tank_lp_l + damp_a * (tl - inst->tank_lp_l));
            inst->tank_lp_r = flush_denormal(inst->tank_lp_r + damp_a * (tr - inst->tank_lp_r));
            float fb = clampf(tank_fb * (0.55f + 0.60f * space_n), 0.0f, 0.62f);
            inst->tank_l[inst->tank_idx] = tanhf((apl * 0.68f + inst->tank_lp_r * fb) * 0.85f);
            inst->tank_r[inst->tank_idx] = tanhf((apr * 0.68f + inst->tank_lp_l * fb) * 0.85f);
            inst->tank_idx = (inst->tank_idx + 1u) % cap;
            wet_l = inst->tank_lp_l;
            wet_r = inst->tank_lp_r;
        }

        float wet_mix = clampf(0.16f + 0.34f * space_n, 0.0f, 0.50f);
        float ml = (sig_l * 0.70f + apl * 0.30f) * (1.0f - 0.16f * wet_mix) + wet_l * wet_mix;
        float mr = (sig_r * 0.70f + apr * 0.30f) * (1.0f - 0.16f * wet_mix) + wet_r * wet_mix;

        float width = 0.68f + 0.36f * morph_n;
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

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.78f) * 1.15f);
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
    sr_create, sr_destroy, sr_reset, sr_set_sample_rate,
    sr_get_io_spec, sr_get_param_count, sr_get_param_info,
    sr_set_param, sr_get_param, sr_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
