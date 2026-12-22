#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FB_TWO_PI (6.28318530717958647692f)
#define FB_DEFAULT_SEED 1337ULL

enum {
    P_BASE_HZ = 0, P_RATIO = 1, P_MOD_IDX = 2, P_IDX_DEC_MS = 3,
    P_AMP_DEC_MS = 4, P_TONE_LP_HZ = 5, P_LEVEL = 6, P_COUNT = 7
};

typedef struct fb_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float ph_c, ph_m, idx_env, amp_env, declick, trig_acc, lp;
    float dc_x, dc_y, last_l, last_r;
} fb_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "base_hz",    "Base Hz",    "Hz", "FM",     65.0f,  1400.0f, 320.0f, 1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "ratio",      "Ratio",      "",   "FM",     0.5f,   8.0f,    2.0f,   0.05f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "mod_index",  "Mod Index",  "",   "FM",     0.0f,   6.0f,    2.2f,   0.05f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "idx_dec_ms", "Idx Dec ms", "ms", "Env",    10.0f,  600.0f,  95.0f,  2.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "amp_dec_ms", "Amp Dec ms", "ms", "Env",    15.0f,  900.0f,  180.0f, 2.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 5u, "tone_lp_hz", "Tone LP Hz", "Hz", "Filter", 300.0f, 8500.0f, 3800.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.72f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, FB_TWO_PI);
    return x < 0.0f ? x + FB_TWO_PI : x;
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
static inline float rnd01(fb_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}
static void fb_reset_state(fb_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : FB_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->ph_c = wrap2pi(rnd01(inst) * FB_TWO_PI);
    inst->ph_m = wrap2pi(rnd01(inst) * FB_TWO_PI);
    inst->idx_env = 0.6f; inst->amp_env = 0.6f; inst->declick = 1.0f;
    inst->trig_acc = 0.0f; inst->lp = 0.0f;
    inst->dc_x = inst->dc_y = inst->last_l = inst->last_r = 0.0f;
}
static void fb_trig(fb_inst_t* inst, float vel) {
    float v = clampf(0.55f + 0.45f * vel, 0.25f, 1.0f);
    inst->idx_env = 0.35f * inst->idx_env + 0.65f * v;
    inst->amp_env = 0.35f * inst->amp_env + 0.65f * v;
    inst->declick = 0.02f;
    inst->lp *= 0.6f;
}
static synaps_dsp_status_t fb_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    fb_inst_t* inst = (fb_inst_t*)calloc(1, sizeof(fb_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    fb_reset_state(inst, FB_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void fb_destroy(synaps_dsp_instance_t* instance) { free(instance); }
static synaps_dsp_status_t fb_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    fb_reset_state((fb_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t fb_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    fb_inst_t* inst = (fb_inst_t*)instance;
    inst->sr = sr; inst->max_block = mb; fb_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void fb_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const fb_inst_t* inst = (const fb_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t fb_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t fb_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t fb_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    fb_inst_t* inst = (fb_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float fb_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const fb_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t fb_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    fb_inst_t* inst = (fb_inst_t*)instance;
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
                while (f > 1400.0f) f *= 0.5f;
                while (f < 65.0f) f *= 2.0f;
                inst->params[P_BASE_HZ] = clampf(f, 65.0f, 1400.0f);
            }
            fb_trig(inst, ev->data2 > 0 ? (float)ev->data2 / 127.0f : 0.8f);
        }
    }

    float sc = clampf(FB_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-FB_TWO_PI * 160.0f * inv_sr);
    float dc_r = expf(-FB_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float fc = clampf(inst->smooth[P_BASE_HZ] * powf(2.0f, cv0 * 0.3f), 65.0f, 1600.0f);
        float ratio = clampf(inst->smooth[P_RATIO], 0.5f, 8.0f);
        float midx = clampf(inst->smooth[P_MOD_IDX], 0.0f, 6.0f);
        float id_s = clampf(inst->smooth[P_IDX_DEC_MS] * 0.001f, 0.01f, 0.6f);
        float ad_s = clampf(inst->smooth[P_AMP_DEC_MS] * 0.001f, 0.015f, 0.9f);
        float lp_hz = clampf(inst->smooth[P_TONE_LP_HZ], 300.0f, 8500.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += 3.0f * inv_sr;
        if (inst->trig_acc >= 1.0f) { inst->trig_acc -= 1.0f; fb_trig(inst, 0.72f + 0.22f * rnd01(inst)); }

        inst->idx_env *= expf(-inv_sr / id_s);
        inst->amp_env *= expf(-inv_sr / ad_s);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        inst->ph_m = wrap2pi(inst->ph_m + FB_TWO_PI * (fc * ratio) * inv_sr);
        float m0 = sinf(inst->ph_m);
        float mod_sig = (0.82f * m0 + 0.18f * sinf(inst->ph_m * 0.5f + 0.35f * m0)) * midx * inst->idx_env;
        inst->ph_c = wrap2pi(inst->ph_c + FB_TWO_PI * fc * inv_sr);
        float car = sinf(inst->ph_c + mod_sig) * inst->amp_env * (0.35f + 0.65f * dcs);

        float fa = clampf(FB_TWO_PI * lp_hz * inv_sr, 0.005f, 0.75f);
        inst->lp += fa * (car - inst->lp);

        float dc = inst->lp - inst->dc_x + dc_r * inst->dc_y;
        inst->dc_x = inst->lp; inst->dc_y = dc;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.90f, 0.0f, 0.94f);
        float y = softclip(dc * g, 0.65f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        y = clampf(y, pl - max_step, pl + max_step);
        ol[i] = y;
        orr[i] = clampf(y * (0.92f + 0.08f * sinf(inst->ph_m)), pr - max_step, pr + max_step);
        inst->last_l = ol[i]; inst->last_r = orr[i];
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    fb_create, fb_destroy, fb_reset, fb_set_sr, fb_io,
    fb_pcount, fb_pinfo, fb_sparam, fb_gparam, fb_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
