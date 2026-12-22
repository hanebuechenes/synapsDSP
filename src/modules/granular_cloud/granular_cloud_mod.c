#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define GC_TWO_PI (6.28318530717958647692f)
#define GC_GRAINS 4u
#define GC_BUF_SEC 1.80f
#define GC_DEFAULT_SEED 1337ULL

enum {
    P_PITCH_HZ = 0, P_GRAIN_MS = 1, P_DENSITY = 2, P_FREEZE = 3,
    P_FILTER_HZ = 4, P_SPREAD = 5, P_LEVEL = 6, P_COUNT = 7
};

typedef struct gc_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float src_ph, grain_ph[GC_GRAINS], grain_rate[GC_GRAINS];
    float declick, lp_l, lp_r;
    float* buf_l; float* buf_r; uint32_t cap, widx;
    float dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} gc_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "pitch_hz",  "Pitch Hz",  "Hz", "Grain",  55.0f,  660.0f,  146.0f, 1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "grain_ms",  "Grain ms",  "ms", "Grain",  15.0f,  260.0f,  75.0f,  2.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 2u, "density",   "Density",   "",   "Grain",  0.1f,   1.0f,    0.65f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "freeze",    "Freeze",    "",   "Cloud",  0.0f,   1.0f,    0.35f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "filter_hz", "Filter Hz", "Hz", "Filter", 140.0f, 5600.0f, 1400.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 5u, "spread",    "Spread",    "",   "Cloud",  0.0f,   1.0f,    0.72f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",     "Level",     "",   "Output", 0.0f,   1.0f,    0.70f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, GC_TWO_PI);
    return x < 0.0f ? x + GC_TWO_PI : x;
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
static inline float rnd01(gc_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}
static synaps_dsp_status_t gc_realloc(gc_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)GC_BUF_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* l = (float*)calloc((size_t)cap, sizeof(float));
    float* r = (float*)calloc((size_t)cap, sizeof(float));
    if (!l || !r) { free(l); free(r); return SYNAPS_DSP_ERR_ALLOC; }
    free(inst->buf_l); free(inst->buf_r);
    inst->buf_l = l; inst->buf_r = r; inst->cap = cap; inst->widx = 0u;
    return SYNAPS_DSP_OK;
}
static void gc_reset_state(gc_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : GC_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->src_ph = wrap2pi(rnd01(inst) * GC_TWO_PI);
    for (uint32_t g = 0u; g < GC_GRAINS; ++g) {
        inst->grain_ph[g] = (float)g / (float)GC_GRAINS;
        inst->grain_rate[g] = 0.75f + 0.5f * rnd01(inst);
    }
    inst->declick = 1.0f; inst->lp_l = inst->lp_r = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
    inst->widx = 0u;
    if (inst->buf_l && inst->cap > 0u) memset(inst->buf_l, 0, (size_t)inst->cap * sizeof(float));
    if (inst->buf_r && inst->cap > 0u) memset(inst->buf_r, 0, (size_t)inst->cap * sizeof(float));
}
static synaps_dsp_status_t gc_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    gc_inst_t* inst = (gc_inst_t*)calloc(1, sizeof(gc_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    if (gc_realloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    gc_reset_state(inst, GC_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void gc_destroy(synaps_dsp_instance_t* instance) {
    gc_inst_t* inst = (gc_inst_t*)instance;
    if (!inst) return;
    free(inst->buf_l); free(inst->buf_r); free(inst);
}
static synaps_dsp_status_t gc_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    gc_reset_state((gc_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t gc_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    gc_inst_t* inst = (gc_inst_t*)instance;
    if (gc_realloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb; gc_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void gc_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const gc_inst_t* inst = (const gc_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t gc_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t gc_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t gc_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    gc_inst_t* inst = (gc_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float gc_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const gc_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t gc_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    gc_inst_t* inst = (gc_inst_t*)instance;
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
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f))) {
            inst->declick = 0.02f;
        }
    }

    float sc = clampf(GC_TWO_PI * 22.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-GC_TWO_PI * 150.0f * inv_sr);
    float dc_r = expf(-GC_TWO_PI * 18.0f * inv_sr);
    uint32_t cap = inst->cap;

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float phz = clampf(inst->smooth[P_PITCH_HZ], 55.0f, 660.0f);
        float gms = clampf(inst->smooth[P_GRAIN_MS], 15.0f, 260.0f);
        float dens = clampf(inst->smooth[P_DENSITY], 0.1f, 1.0f);
        float frz = clampf(inst->smooth[P_FREEZE], 0.0f, 1.0f);
        float fcut = clampf(inst->smooth[P_FILTER_HZ], 140.0f, 5600.0f);
        float spr = clampf(inst->smooth[P_SPREAD], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        inst->src_ph = wrap2pi(inst->src_ph + GC_TWO_PI * phz * inv_sr);
        float src = sinf(inst->src_ph) * 0.45f + sinf(inst->src_ph * 1.5f) * 0.22f;

        if (frz < 0.85f) {
            inst->buf_l[inst->widx] = src;
            inst->buf_r[inst->widx] = src * 0.92f;
            inst->widx = (inst->widx + 1u) % cap;
        }

        float g_len_s = gms * 0.001f;
        float g_rate = 1.0f / (g_len_s > 0.01f ? g_len_s : 0.01f);
        float gl = 0.0f, gr = 0.0f;
        for (uint32_t g = 0u; g < GC_GRAINS; ++g) {
            inst->grain_ph[g] += g_rate * (0.6f + 0.5f * dens) * inv_sr;
            if (inst->grain_ph[g] >= 1.0f) {
                inst->grain_ph[g] -= 1.0f;
                inst->grain_rate[g] = 0.65f + 0.70f * rnd01(inst);
            }
            float win = sinf(inst->grain_ph[g] * (float)M_PI);
            win *= win;
            uint32_t off = (uint32_t)((0.05f + 0.35f * (float)g / (float)GC_GRAINS) * (float)sr);
            uint32_t idx = (inst->widx + cap - (off % (cap - 4u)) - 2u) % cap;
            float pan = (float)g / (float)(GC_GRAINS - 1u);
            gl += inst->buf_l[idx] * win * (0.35f * (1.0f - 0.4f * spr * pan));
            gr += inst->buf_r[idx] * win * (0.35f * (1.0f - 0.4f * spr * (1.0f - pan)));
        }

        float fa = clampf(GC_TWO_PI * fcut * inv_sr, 0.003f, 0.65f);
        inst->lp_l += fa * (gl * (0.35f + 0.65f * dcs) - inst->lp_l);
        inst->lp_r += fa * (gr * (0.35f + 0.65f * dcs) - inst->lp_r);

        float dcl = inst->lp_l - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = inst->lp_l; inst->dc_yl = dcl;
        float dcr = inst->lp_r - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = inst->lp_r; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.88f, 0.0f, 0.92f);
        float sp = 0.07f * sinf(inst->src_ph * 0.5f);
        float yl = softclip((dcl + sp * dcr) * g, 0.62f);
        float yr = softclip((dcr - sp * dcl) * g, 0.62f);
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
    gc_create, gc_destroy, gc_reset, gc_set_sr, gc_io,
    gc_pcount, gc_pinfo, gc_sparam, gc_gparam, gc_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
