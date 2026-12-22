#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define NT_TWO_PI (6.28318530717958647692f)
#define NT_DEFAULT_SEED 1337ULL

enum {
    P_COLOR = 0, P_BP_HZ = 1, P_Q = 2, P_BURST_MS = 3, P_FADE_MS = 4, P_LEVEL = 5, P_COUNT = 6
};

typedef struct nt_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float pink_b0, pink_b1, pink_b2;
    float bp_l, bp_r, band_l, band_r;
    float env, declick, trig_acc;
    float dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} nt_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "color",    "Color",    "",   "Noise",  0.0f,   2.0f,    1.0f,   1.0f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_INTEGER },
    { 1u, "bp_hz",    "BP Hz",    "Hz", "Filter", 180.0f, 9500.0f, 1900.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 2u, "q",        "Q",        "",   "Filter", 0.3f,   6.0f,    1.6f,   0.05f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "burst_ms", "Burst ms", "ms", "Env",    25.0f,  1200.0f, 220.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "fade_ms",  "Fade ms",  "ms", "Env",    10.0f,  800.0f,  90.0f,  2.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 5u, "level",    "Level",    "",   "Output", 0.0f,   1.0f,    0.68f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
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
static inline float rnd_sym(nt_inst_t* inst) {
    float u = (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
    return 2.0f * u - 1.0f;
}
static void nt_reset_state(nt_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : NT_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->pink_b0 = inst->pink_b1 = inst->pink_b2 = 0.0f;
    inst->bp_l = inst->bp_r = inst->band_l = inst->band_r = 0.0f;
    inst->env = 0.6f; inst->declick = 1.0f; inst->trig_acc = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
}
static void nt_trig(nt_inst_t* inst) {
    inst->env = 0.4f * inst->env + 0.6f * 0.85f;
    inst->declick = 0.02f;
}
static synaps_dsp_status_t nt_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    nt_inst_t* inst = (nt_inst_t*)calloc(1, sizeof(nt_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    nt_reset_state(inst, NT_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void nt_destroy(synaps_dsp_instance_t* instance) { free(instance); }
static synaps_dsp_status_t nt_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    nt_reset_state((nt_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t nt_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    nt_inst_t* inst = (nt_inst_t*)instance;
    inst->sr = sr; inst->max_block = mb; nt_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void nt_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const nt_inst_t* inst = (const nt_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t nt_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t nt_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t nt_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    nt_inst_t* inst = (nt_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float nt_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const nt_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t nt_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    nt_inst_t* inst = (nt_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if ((ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) ||
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f))) nt_trig(inst);
    }

    float sc = clampf(NT_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-NT_TWO_PI * 150.0f * inv_sr);
    float dc_r = expf(-NT_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        int col = (int)lroundf(clampf(inst->smooth[P_COLOR], 0.0f, 2.0f));
        float bp_hz = clampf(inst->smooth[P_BP_HZ], 180.0f, 9500.0f);
        float q = clampf(inst->smooth[P_Q], 0.3f, 6.0f);
        float b_s = clampf(inst->smooth[P_BURST_MS] * 0.001f, 0.025f, 1.2f);
        float f_s = clampf(inst->smooth[P_FADE_MS] * 0.001f, 0.01f, 0.8f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += (1.0f / (b_s + f_s + 0.12f)) * inv_sr;
        if (inst->trig_acc >= 1.0f) { inst->trig_acc -= 1.0f; nt_trig(inst); }
        inst->env *= expf(-inv_sr / b_s);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        float w1 = rnd_sym(inst), w2 = rnd_sym(inst);
        if (col == 1) {
            inst->pink_b0 = 0.99765f * inst->pink_b0 + w1 * 0.0990460f;
            inst->pink_b1 = 0.96300f * inst->pink_b1 + w1 * 0.2965164f;
            inst->pink_b2 = 0.57000f * inst->pink_b2 + w1 * 1.0526913f;
            w1 = (inst->pink_b0 + inst->pink_b1 + inst->pink_b2 + w1 * 0.1848f) * 0.25f;
            w2 *= 0.65f;
        } else if (col == 2) {
            if (fabsf(w1) < 0.86f) w1 *= 0.12f;
            if (fabsf(w2) < 0.86f) w2 *= 0.12f;
        }

        float fa = clampf(NT_TWO_PI * bp_hz * inv_sr, 0.004f, 0.65f);
        float damp = clampf(1.0f / q, 0.18f, 1.6f);
        float cross = 0.08f * clampf(1.0f / (1.0f + damp), 0.1f, 0.9f);
        inst->bp_l += fa * ((w1 + cross * inst->band_r - damp * inst->band_l) - inst->bp_l);
        inst->band_l += fa * (inst->bp_l - inst->band_l);
        inst->bp_r += fa * ((w2 + cross * inst->band_l - damp * inst->band_r) - inst->bp_r);
        inst->band_r += fa * (inst->bp_r - inst->band_r);

        float amp = (0.12f + 0.88f * inst->env) * (0.35f + 0.65f * dcs);
        float sl = inst->band_l * amp, sr_v = inst->band_r * amp;

        float dcl = sl - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = sl; inst->dc_yl = dcl;
        float dcr = sr_v - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = sr_v; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.88f, 0.0f, 0.92f);
        float yl = softclip(dcl * g, 0.60f);
        float yr = softclip(dcr * g, 0.60f);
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
    nt_create, nt_destroy, nt_reset, nt_set_sr, nt_io,
    nt_pcount, nt_pinfo, nt_sparam, nt_gparam, nt_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
