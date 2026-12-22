#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define TE_TWO_PI (6.28318530717958647692f)
#define TE_DLY_SEC 1.60f
#define TE_DEFAULT_SEED 1337ULL

enum {
    P_ROOT_HZ = 0, P_TIME_MS = 1, P_FEEDBACK = 2, P_WOW = 3,
    P_LP_HZ = 4, P_WET_DRY = 5, P_LEVEL = 6, P_COUNT = 7
};

typedef struct te_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float ph, env, declick, trig_acc, wow_ph, lp_l, lp_r;
    float* dl; float* dr; uint32_t cap, widx;
    float dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} te_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "root_hz",  "Root Hz",  "Hz", "Source", 55.0f,  440.0f,  110.0f, 1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "time_ms",  "Time ms",  "ms", "Tape",   45.0f,  1300.0f, 380.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 2u, "feedback", "Feedback", "",   "Tape",   0.0f,   0.85f,   0.56f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "wow",      "Wow",      "",   "Tape",   0.0f,   1.0f,    0.32f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "lp_hz",    "LP Hz",    "Hz", "Filter", 180.0f, 5200.0f, 1550.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 5u, "wet_dry",  "Wet/Dry",  "",   "Tape",   0.0f,   1.0f,    0.62f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 6u, "level",    "Level",    "",   "Output", 0.0f,   1.0f,    0.72f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, TE_TWO_PI);
    return x < 0.0f ? x + TE_TWO_PI : x;
}
static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x), k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f, over = ax - k, span = c - k;
    return s * (k + span * (over / (over + span)));
}
static synaps_dsp_status_t te_realloc(te_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)TE_DLY_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* l = (float*)calloc((size_t)cap, sizeof(float));
    float* r = (float*)calloc((size_t)cap, sizeof(float));
    if (!l || !r) { free(l); free(r); return SYNAPS_DSP_ERR_ALLOC; }
    free(inst->dl); free(inst->dr);
    inst->dl = l; inst->dr = r; inst->cap = cap; inst->widx = 0u;
    return SYNAPS_DSP_OK;
}
static void te_reset_state(te_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : TE_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->ph = 0.0f; inst->env = 0.6f; inst->declick = 1.0f;
    inst->trig_acc = 0.0f; inst->wow_ph = 0.0f; inst->lp_l = inst->lp_r = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
    inst->widx = 0u;
    if (inst->dl && inst->cap > 0u) memset(inst->dl, 0, (size_t)inst->cap * sizeof(float));
    if (inst->dr && inst->cap > 0u) memset(inst->dr, 0, (size_t)inst->cap * sizeof(float));
}
static synaps_dsp_status_t te_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    te_inst_t* inst = (te_inst_t*)calloc(1, sizeof(te_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    if (te_realloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    te_reset_state(inst, TE_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void te_destroy(synaps_dsp_instance_t* instance) {
    te_inst_t* inst = (te_inst_t*)instance;
    if (!inst) return;
    free(inst->dl); free(inst->dr); free(inst);
}
static synaps_dsp_status_t te_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    te_reset_state((te_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t te_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    te_inst_t* inst = (te_inst_t*)instance;
    if (te_realloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb; te_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void te_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const te_inst_t* inst = (const te_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t te_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t te_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t te_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    te_inst_t* inst = (te_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float te_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const te_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t te_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    te_inst_t* _s = (te_inst_t*)instance;
    if (_s && ctx && ctx->events && ctx->num_events > 0u) {
        for (uint32_t _ev_i = 0u; _ev_i < ctx->num_events; ++_ev_i) {
            const synaps_dsp_event_t* _ev = &ctx->events[_ev_i];
            if (_ev->type == SYNAPS_DSP_EVENT_CC && _ev->data1 >= 0 && (uint32_t)_ev->data1 < P_COUNT) {
                uint32_t _idx = (uint32_t)_ev->data1;
                float _norm = _ev->value;
                if (_norm > 1.0f) _norm = _norm / 127.0f;
                if (_norm < 0.0f) _norm = 0.0f;
                if (_norm > 1.0f) _norm = 1.0f;
                float _lo = g_params[_idx].min_val, _hi = g_params[_idx].max_val;
                _s->params[_idx] = _lo + _norm * (_hi - _lo);
            }
                if (_ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (_ev->data2 > 0 || _ev->value > 0.0f) && _ev->data1 > 0 && _ev->data1 < 128) {
                    float hz = 440.0f * powf(2.0f, ((float)_ev->data1 - 69.0f) / 12.0f);
                    float lo = g_params[0].min_val, hi = g_params[0].max_val;
                    _s->params[0] = hz < lo ? lo : (hz > hi ? hi : hz);
                    _s->env = 1.0f;
                }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    te_inst_t* inst = (te_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    float sc = clampf(TE_TWO_PI * 22.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-TE_TWO_PI * 150.0f * inv_sr);
    float dc_r = expf(-TE_TWO_PI * 20.0f * inv_sr);
    uint32_t cap = inst->cap;

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float root = clampf(inst->smooth[P_ROOT_HZ], 55.0f, 440.0f);
        float t_ms = clampf(inst->smooth[P_TIME_MS], 45.0f, 1300.0f);
        float fb = clampf(inst->smooth[P_FEEDBACK], 0.0f, 0.78f);
        float wow = clampf(inst->smooth[P_WOW], 0.0f, 1.0f);
        float lp_hz = clampf(inst->smooth[P_LP_HZ], 180.0f, 5200.0f);
        float wd = clampf(inst->smooth[P_WET_DRY], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += 1.4f * inv_sr;
        if (inst->trig_acc >= 1.0f) { inst->trig_acc -= 1.0f; inst->env = 0.85f; inst->declick = 0.02f; }
        inst->env *= expf(-inv_sr / 0.18f);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        inst->wow_ph = wrap2pi(inst->wow_ph + TE_TWO_PI * 0.65f * inv_sr);
        float mod = sinf(inst->wow_ph) * wow * 0.012f;

        inst->ph = wrap2pi(inst->ph + TE_TWO_PI * root * inv_sr);
        float dry = (sinf(inst->ph) + 0.3f * sinf(inst->ph * 2.0f)) * 0.35f * inst->env * (0.35f + 0.65f * dcs);

        float d_samp = clampf((float)sr * t_ms * 0.001f * (1.0f + mod), 32.0f, (float)(cap - 8u));
        uint32_t di = (uint32_t)d_samp;
        float frac = d_samp - (float)di;
        uint32_t i0 = (inst->widx + cap - di) % cap;
        uint32_t i1 = (i0 + cap - 1u) % cap;
        float el = inst->dl[i0] + frac * (inst->dl[i1] - inst->dl[i0]);
        float er = inst->dr[i0] + frac * (inst->dr[i1] - inst->dr[i0]);

        float fa = clampf(TE_TWO_PI * lp_hz * inv_sr, 0.004f, 0.68f);
        inst->lp_l += fa * (softclip(dry * 0.65f + er * fb, 0.78f) - inst->lp_l);
        inst->lp_r += fa * (softclip(dry * (0.55f + 0.05f * sinf(inst->wow_ph)) + el * fb * 1.04f, 0.78f) - inst->lp_r);
        inst->dl[inst->widx] = inst->lp_l;
        inst->dr[inst->widx] = inst->lp_r;
        inst->widx = (inst->widx + 1u) % cap;

        float ml = dry * (1.0f - 0.5f * wd) + inst->lp_l * (0.35f + 0.55f * wd);
        float mr = dry * (1.0f - 0.5f * wd) + inst->lp_r * (0.35f + 0.55f * wd);

        float dcl = ml - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = ml; inst->dc_yl = dcl;
        float dcr = mr - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = mr; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.88f, 0.0f, 0.92f);
        float yl = softclip(dcl * g, 0.65f);
        float yr = softclip(dcr * g, 0.65f);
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
    te_create, te_destroy, te_reset, te_set_sr, te_io,
    te_pcount, te_pinfo, te_sparam, te_gparam, te_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
