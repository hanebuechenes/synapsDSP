#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define PS_TWO_PI (6.28318530717958647692f)
#define PS_DEFAULT_SEED 1337ULL

enum {
    P_RATE_HZ = 0, P_GATE = 1, P_ACCENT = 2, P_PITCH_HZ = 3, P_CUTOFF_HZ = 4, P_LEVEL = 5, P_COUNT = 6
};

typedef struct ps_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float step_acc, env, declick, osc_ph, lp;
    uint32_t step_i;
    float dc_x, dc_y, out_dc_xl, out_dc_xr, out_dc_yl, out_dc_yr, last_l, last_r;
} ps_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "rate_hz",   "Rate Hz",   "Hz", "Seq",    1.0f,   20.0f,   8.0f,   0.1f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "gate",      "Gate",      "",   "Seq",    0.08f,  0.90f,   0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "accent",    "Accent",    "",   "Seq",    0.0f,   1.0f,    0.55f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "pitch_hz",  "Pitch Hz",  "Hz", "Pulse",  45.0f,  520.0f,  110.0f, 1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "cutoff_hz", "Cutoff Hz", "Hz", "Filter", 160.0f, 6400.0f, 1800.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 5u, "level",     "Level",     "",   "Output", 0.0f,   1.0f,    0.72f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, PS_TWO_PI);
    return x < 0.0f ? x + PS_TWO_PI : x;
}
static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x), k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f, over = ax - k, span = c - k;
    return s * (k + span * (over / (over + span)));
}
static void ps_reset_state(ps_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : PS_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->step_acc = 0.0f; inst->env = 0.5f; inst->declick = 1.0f;
    inst->osc_ph = 0.0f; inst->lp = 0.0f; inst->step_i = 0u;
    inst->dc_x = inst->dc_y = inst->out_dc_xl = inst->out_dc_xr = inst->out_dc_yl = inst->out_dc_yr = inst->last_l = inst->last_r = 0.0f;
}
static synaps_dsp_status_t ps_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    ps_inst_t* inst = (ps_inst_t*)calloc(1, sizeof(ps_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    ps_reset_state(inst, PS_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void ps_destroy(synaps_dsp_instance_t* instance) { free(instance); }
static synaps_dsp_status_t ps_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ps_reset_state((ps_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t ps_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    ps_inst_t* inst = (ps_inst_t*)instance;
    inst->sr = sr; inst->max_block = mb; ps_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void ps_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const ps_inst_t* inst = (const ps_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t ps_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t ps_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t ps_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    ps_inst_t* inst = (ps_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float ps_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const ps_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t ps_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    ps_inst_t* _s = (ps_inst_t*)instance;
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
                    float lo = g_params[3].min_val, hi = g_params[3].max_val;
                    _s->params[3] = hz < lo ? lo : (hz > hi ? hi : hz);
                    _s->env = 1.0f;
                }
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    ps_inst_t* inst = (ps_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    static const float steps[8] = { 1.0f, 1.0f, 1.49831f, 1.0f, 1.18921f, 1.33484f, 1.49831f, 2.0f };
    float sc = clampf(PS_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-PS_TWO_PI * 160.0f * inv_sr);
    float dc_r = expf(-PS_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float rate = clampf(inst->smooth[P_RATE_HZ], 1.0f, 20.0f);
        float gate = clampf(inst->smooth[P_GATE], 0.08f, 0.90f);
        float acc = clampf(inst->smooth[P_ACCENT], 0.0f, 1.0f);
        float phz = clampf(inst->smooth[P_PITCH_HZ], 45.0f, 520.0f);
        float cut = clampf(inst->smooth[P_CUTOFF_HZ], 160.0f, 6400.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->step_acc += rate * inv_sr;
        if (inst->step_acc >= 1.0f) {
            inst->step_acc -= 1.0f;
            inst->step_i = (inst->step_i + 1u) % 8u;
            float is_acc = (inst->step_i == 0u || inst->step_i == 4u) ? (0.4f + 0.6f * acc) : 0.15f;
            inst->env = 0.35f * inst->env + 0.65f * clampf(0.45f + 0.55f * is_acc, 0.25f, 1.0f);
            inst->declick = 0.02f;
        }
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;
        float g_on = (inst->step_acc <= gate) ? 1.0f : 0.1f;

        float f = clampf(phz * steps[inst->step_i], 32.0f, 2400.0f);
        inst->osc_ph = wrap2pi(inst->osc_ph + PS_TWO_PI * f * inv_sr);
        float w = 0.28f * sinf(inst->osc_ph * 0.5f) + 0.85f * sinf(inst->osc_ph) + 0.42f * sinf(inst->osc_ph * 2.0f);

        float fa = clampf(PS_TWO_PI * cut * (0.5f + 0.9f * inst->env) * inv_sr, 0.004f, 0.70f);
        inst->lp += fa * (w * g_on * inst->env * (0.35f + 0.65f * dcs) - inst->lp);

        float dc = inst->lp - inst->dc_x + dc_r * inst->dc_y;
        inst->dc_x = inst->lp; inst->dc_y = dc;
        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.80f, 0.0f, 0.88f);
        float y = softclip(dc * g, 0.65f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        y = clampf(y, pl - max_step, pl + max_step);
        float side_env = 0.22f * sinf(inst->osc_ph * 0.5f + 0.65f) * g_on * (0.4f + 0.6f * inst->env);
        float yr = softclip(dc * g * 0.94f + side_env * g, 0.65f);
        float y_diff = 0.5f * (y - yr);
        float y_mid  = 0.5f * (y + yr);
        float l_out = clampf(y_mid + y_diff * 1.15f, pl - max_step, pl + max_step);
        float r_out = clampf(y_mid - y_diff * 1.15f, pr - max_step, pr + max_step);
        float od_l = l_out - inst->out_dc_xl + dc_r * inst->out_dc_yl;
        inst->out_dc_xl = l_out; inst->out_dc_yl = od_l;
        float od_r = r_out - inst->out_dc_xr + dc_r * inst->out_dc_yr;
        inst->out_dc_xr = r_out; inst->out_dc_yr = od_r;
        ol[i] = od_l;
        orr[i] = od_r;
        inst->last_l = ol[i]; inst->last_r = orr[i];
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    ps_create, ps_destroy, ps_reset, ps_set_sr, ps_io,
    ps_pcount, ps_pinfo, ps_sparam, ps_gparam, ps_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
