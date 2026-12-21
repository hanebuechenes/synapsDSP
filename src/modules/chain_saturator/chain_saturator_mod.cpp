#include "synaps_dsp.h"
#include "synaps_dsp_core.hpp"
#include <unordered_map>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#define CSAT_TWO_PI (6.28318530717958647692f)
#define CSAT_DEFAULT_SEED 1337ULL

enum {
    P_DRIVE = 0, P_FOLD = 1, P_TONE_HZ = 2, P_MIX = 3, P_LEVEL = 4, P_COUNT = 5
};

typedef struct csat_inst {
    double sr; uint32_t max_block; uint64_t seed;
    float params[P_COUNT], smooth[P_COUNT];
    float lp_l, lp_r, dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} csat_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "drive",   "Drive",   "",   "Drive",  0.0f,   1.0f,    0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 1u, "fold",    "Fold",    "",   "Drive",  0.0f,   1.0f,    0.30f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "tone_hz", "Tone Hz", "Hz", "Filter", 280.0f, 11000.0f, 4800.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "mix",     "Mix",     "",   "Output", 0.0f,   1.0f,    1.0f,   0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",   "Level",   "",   "Output", 0.0f,   1.0f,    0.78f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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
static inline float sat_stage(float x, float drv, float fold) {
    float g = 1.0f + drv * 3.5f;
    float y = tanhf(x * g);
    if (fold > 0.01f) {
        y = sinf(y * (1.0f + fold * 3.2f));
    }
    return y;
}
static void csat_reset_state(csat_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : CSAT_DEFAULT_SEED;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->lp_l = inst->lp_r = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
}
static synaps_dsp_status_t csat_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    csat_inst_t* inst = (csat_inst_t*)calloc(1, sizeof(csat_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    csat_reset_state(inst, CSAT_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
extern "C" void synaps_erase_csat_destroy(const synaps_dsp_instance_t* inst);
static void csat_destroy(synaps_dsp_instance_t* i) {
    synaps_erase_csat_destroy(i);
    free(i); }
static synaps_dsp_status_t csat_reset(synaps_dsp_instance_t* i, uint64_t seed) {
    if (!i) return SYNAPS_DSP_ERR_INVALID_ARG;
    csat_reset_state((csat_inst_t*)i, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t csat_set_sr(synaps_dsp_instance_t* i, double sr, uint32_t mb) {
    if (!i || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    csat_inst_t* inst = (csat_inst_t*)i; inst->sr = sr; inst->max_block = mb;
    csat_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void csat_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const csat_inst_t* inst = (const csat_inst_t*)instance;
    s->audio_inputs = 2u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t csat_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t csat_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t csat_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    csat_inst_t* inst = (csat_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float csat_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const csat_inst_t*)instance)->params[idx];
}
// synaps_dsp_core_per_instance

namespace {
struct csat_process_core_state {
    synaps::dsp::DcBlocker dc_l;
    synaps::dsp::DcBlocker dc_r;
    synaps::dsp::TanhAdaa adaa_l;
    synaps::dsp::TanhAdaa adaa_r;
};
std::unordered_map<const synaps_dsp_instance_t*, csat_process_core_state> g_csat_process_core_map;
} // namespace

static synaps_dsp_status_t csat_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    // synaps_dsp_core_wave2
    synaps::dsp::ScopedFtzdaz _ftz_guard;
    auto& _core_st = g_csat_process_core_map[instance];

    csat_inst_t* _s = (csat_inst_t*)instance;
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
        }
    }

    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    csat_inst_t* inst = (csat_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    const float* il = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : NULL;
    const float* ir = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1] : il;
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    float sc = clampf(CSAT_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-CSAT_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float drv = clampf(inst->smooth[P_DRIVE], 0.0f, 1.0f);
        float fold = clampf(inst->smooth[P_FOLD], 0.0f, 1.0f);
        float tone = clampf(inst->smooth[P_TONE_HZ], 280.0f, 11000.0f);
        float mix = clampf(inst->smooth[P_MIX], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        float in_l = il ? clampf(il[i], -2.0f, 2.0f) : 0.0f;
        float in_r = ir ? clampf(ir[i], -2.0f, 2.0f) : in_l;

        float wl = sat_stage(in_l, drv, fold);
        float wr = sat_stage(in_r, drv, fold);
        float fa = clampf(CSAT_TWO_PI * tone * inv_sr, 0.005f, 0.80f);
        inst->lp_l += fa * (wl - inst->lp_l);
        inst->lp_r += fa * (wr - inst->lp_r);

        float ml = in_l * (1.0f - mix) + inst->lp_l * mix;
        float mr = in_r * (1.0f - mix) + inst->lp_r * mix;

        float dcl = ml - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = ml; inst->dc_yl = dcl;
        float dcr = mr - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = mr; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.90f, 0.0f, 0.94f);
        float yl = softclip(dcl * g, 0.68f);
        float yr = softclip(dcr * g, 0.68f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        yl = clampf(yl, pl - max_step, pl + max_step);
        yr = clampf(yr, pr - max_step, pr + max_step);
        yl = _core_st.adaa_l.process(yl, 1.15f);
        yr = _core_st.adaa_r.process(yr, 1.15f);
        yl = _core_st.dc_l.process(yl);
        yr = _core_st.dc_r.process(yr);
        ol[i] = yl; orr[i] = yr;
        inst->last_l = yl; inst->last_r = yr;
    }
    return SYNAPS_DSP_OK;
}
extern "C" const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    csat_create, csat_destroy, csat_reset, csat_set_sr, csat_io,
    csat_pcount, csat_pinfo, csat_sparam, csat_gparam, csat_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }

extern "C" __attribute__((visibility("default"))) void synaps_erase_csat_destroy(const synaps_dsp_instance_t* inst) { if (!inst) return; g_csat_process_core_map.erase(inst); }
