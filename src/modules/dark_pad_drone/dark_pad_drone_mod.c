#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DP_TWO_PI (6.28318530717958647692f)
#define DP_VOICES 6u
#define DP_DLY_SEC 1.60f
#define DP_DEFAULT_SEED 1337ULL

enum {
    P_ROOT_HZ = 0, P_DETUNE = 1, P_SPREAD = 2, P_FILTER_HZ = 3,
    P_RESO = 4, P_ATTACK_MS = 5, P_RELEASE_MS = 6, P_FREEZE = 7,
    P_LEVEL = 8, P_COUNT = 9
};

typedef struct dp_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float ph[DP_VOICES], lfo_ph, env, declick;
    float lp_l, lp_r;
    float* dl; float* dr; uint32_t cap, widx;
    float dc_xl, dc_xr, dc_yl, dc_yr;
    float last_l, last_r;
} dp_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "root_hz",    "Root Hz",    "Hz", "Drone",  36.0f,  220.0f,  65.0f,  0.5f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "detune",     "Detune",     "",   "Pad",    0.0f,   1.0f,    0.42f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "spread",     "Spread",     "",   "Pad",    0.0f,   1.0f,    0.75f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "filter_hz",  "Filter Hz",  "Hz", "Filter", 110.0f, 3600.0f, 780.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "reso",       "Reso",       "",   "Filter", 0.0f,   0.85f,   0.34f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "attack_ms",  "Attack ms",  "ms", "Env",    20.0f,  1500.0f, 240.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "release_ms", "Release ms", "ms", "Env",    60.0f,  2000.0f, 620.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 7u, "freeze",     "Freeze",     "",   "Space",  0.0f,   1.0f,    0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 8u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.70f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, DP_TWO_PI);
    return x < 0.0f ? x + DP_TWO_PI : x;
}
static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x), k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f, over = ax - k, span = c - k;
    return s * (k + span * (over / (over + span)));
}
static inline uint64_t sm64(uint64_t* st) {
    uint64_t z = (*st += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static inline float rnd01(dp_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}
static synaps_dsp_status_t dp_realloc(dp_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)DP_DLY_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* l = (float*)calloc((size_t)cap, sizeof(float));
    float* r = (float*)calloc((size_t)cap, sizeof(float));
    if (!l || !r) { free(l); free(r); return SYNAPS_DSP_ERR_ALLOC; }
    free(inst->dl); free(inst->dr);
    inst->dl = l; inst->dr = r; inst->cap = cap; inst->widx = 0u;
    return SYNAPS_DSP_OK;
}
static void dp_reset_state(dp_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : DP_DEFAULT_SEED;
    inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    for (uint32_t v = 0u; v < DP_VOICES; ++v) inst->ph[v] = wrap2pi(rnd01(inst) * DP_TWO_PI);
    inst->lfo_ph = wrap2pi(rnd01(inst) * DP_TWO_PI);
    inst->env = 0.7f; inst->declick = 1.0f;
    inst->lp_l = inst->lp_r = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = 0.0f;
    inst->last_l = inst->last_r = 0.0f;
    inst->widx = 0u;
    if (inst->dl && inst->cap > 0u) memset(inst->dl, 0, (size_t)inst->cap * sizeof(float));
    if (inst->dr && inst->cap > 0u) memset(inst->dr, 0, (size_t)inst->cap * sizeof(float));
}
static synaps_dsp_status_t dp_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    dp_inst_t* inst = (dp_inst_t*)calloc(1, sizeof(dp_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    if (dp_realloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    dp_reset_state(inst, DP_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}
static void dp_destroy(synaps_dsp_instance_t* instance) {
    dp_inst_t* inst = (dp_inst_t*)instance;
    if (!inst) return;
    free(inst->dl); free(inst->dr); free(inst);
}
static synaps_dsp_status_t dp_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    dp_reset_state((dp_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t dp_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    dp_inst_t* inst = (dp_inst_t*)instance;
    if (dp_realloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb; dp_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void dp_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const dp_inst_t* inst = (const dp_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t dp_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t dp_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t dp_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    dp_inst_t* inst = (dp_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float dp_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const dp_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t dp_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    dp_inst_t* inst = (dp_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if ((ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) ||
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f))) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float f = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (f > 220.0f) f *= 0.5f;
                while (f < 36.0f) f *= 2.0f;
                inst->params[P_ROOT_HZ] = clampf(f, 36.0f, 220.0f);
            }
            inst->declick = 0.02f;
            inst->env = 0.5f * inst->env + 0.5f;
        }
    }

    static const float chord_mult[DP_VOICES] = { 0.5f, 1.0f, 1.18921f, 1.49831f, 1.78180f, 2.0f };
    float sc = clampf(DP_TWO_PI * 20.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-DP_TWO_PI * 140.0f * inv_sr);
    float dc_r = expf(-DP_TWO_PI * 16.0f * inv_sr);
    uint32_t cap = inst->cap;

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float root = clampf(inst->smooth[P_ROOT_HZ] * powf(2.0f, cv0 * 0.25f), 36.0f, 240.0f);
        float det = clampf(inst->smooth[P_DETUNE], 0.0f, 1.0f);
        float spr = clampf(inst->smooth[P_SPREAD], 0.0f, 1.0f);
        float fcut = clampf(inst->smooth[P_FILTER_HZ], 110.0f, 3600.0f);
        float atk_s = clampf(inst->smooth[P_ATTACK_MS] * 0.001f, 0.02f, 1.5f);
        float rel_s = clampf(inst->smooth[P_RELEASE_MS] * 0.001f, 0.06f, 2.0f);
        float frz = clampf(inst->smooth[P_FREEZE], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->lfo_ph = wrap2pi(inst->lfo_ph + DP_TWO_PI * 0.09f * inv_sr);
        float lfo = sinf(inst->lfo_ph);
        float target_env = 0.65f + 0.35f * lfo;
        float tau = target_env > inst->env ? atk_s : rel_s;
        inst->env += (1.0f - expf(-inv_sr / tau)) * (target_env - inst->env);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        float sl = 0.0f, sr_out = 0.0f;
        for (uint32_t v = 0u; v < DP_VOICES; ++v) {
            float cents = ((float)v - 2.5f) * (2.5f + 22.0f * det) + lfo * 5.0f * det;
            float fv = clampf(root * chord_mult[v] * powf(2.0f, cents / 1200.0f), 22.0f, 4000.0f);
            inst->ph[v] = wrap2pi(inst->ph[v] + DP_TWO_PI * fv * inv_sr);
            float w = sinf(inst->ph[v]) + 0.25f * sinf(inst->ph[v] * 2.0f);
            float pan = (float)v / (float)(DP_VOICES - 1u);
            sl += w * (0.14f * (1.0f - 0.45f * spr * pan));
            sr_out += w * (0.14f * (1.0f - 0.45f * spr * (1.0f - pan)));
        }

        float fa = clampf(DP_TWO_PI * fcut * (0.75f + 0.45f * inst->env) * inv_sr, 0.002f, 0.65f);
        inst->lp_l += fa * (sl - inst->lp_l);
        inst->lp_r += fa * (sr_out - inst->lp_r);

        uint32_t d_samples = (uint32_t)clampf((float)sr * 0.34f, 64.0f, (float)(cap - 8u));
        uint32_t ridx = (inst->widx + cap - d_samples) % cap;
        float el = inst->dl[ridx], er = inst->dr[ridx];
        float fb = 0.35f + 0.50f * frz;
        inst->dl[inst->widx] = softclip(inst->lp_l * (1.0f - 0.4f * frz) + er * fb, 0.75f);
        inst->dr[inst->widx] = softclip(inst->lp_r * (1.0f - 0.4f * frz) + el * fb, 0.75f);
        inst->widx = (inst->widx + 1u) % cap;

        float ml = (inst->lp_l * 0.75f + el * 0.45f) * inst->env * (0.35f + 0.65f * dcs);
        float mr = (inst->lp_r * 0.75f + er * 0.45f) * inst->env * (0.35f + 0.65f * dcs);

        float dcl = ml - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = ml; inst->dc_yl = dcl;
        float dcr = mr - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = mr; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.88f, 0.0f, 0.92f);
        float drift = 0.05f * sinf(inst->lfo_ph);
        float yl = softclip((dcl * (1.0f - drift) + dcr * drift) * g, 0.62f);
        float yr = softclip((dcr * (1.0f - drift) - dcl * drift) * g, 0.62f);

        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        yl = clampf(yl, pl - max_step, pl + max_step);
        yr = clampf(yr, pr - max_step, pr + max_step);
        ol[i] = yl; orr[i] = yr;
        inst->last_l = yl; inst->last_r = yr;
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    dp_create, dp_destroy, dp_reset, dp_set_sr, dp_io,
    dp_pcount, dp_pinfo, dp_sparam, dp_gparam, dp_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
