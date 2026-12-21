#include "synaps_dsp.h"
#include "synaps_dsp_core.hpp"
#include <unordered_map>
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define CD_TWO_PI (6.28318530717958647692f)
#define CD_MAX_SEC 1.80f
#define CD_DEFAULT_SEED 1337ULL

enum {
    P_TIME_MS = 0, P_FEEDBACK = 1, P_LP_HZ = 2, P_PINGPONG = 3, P_WET_DRY = 4, P_LEVEL = 5, P_COUNT = 6
};

typedef struct cd_inst {
    double sr; uint32_t max_block; uint64_t seed;
    float params[P_COUNT], smooth[P_COUNT];
    float* dl; float* dr; uint32_t cap, widx;
    float lp_l, lp_r, dc_xl, dc_xr, dc_yl, dc_yr, last_l, last_r;
} cd_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "time_ms",  "Delay ms", "ms", "Delay",  30.0f,  1400.0f, 360.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "feedback", "Feedback", "",   "Delay",  0.0f,   0.85f,   0.52f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "lp_hz",    "LP Cutoff","Hz", "Filter", 160.0f, 7500.0f, 2200.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "pingpong", "PingPong", "",   "Delay",  0.0f,   1.0f,    0.65f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 4u, "wet_dry",  "Wet/Dry",  "",   "Output", 0.0f,   1.0f,    0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "level",    "Level",    "",   "Output", 0.0f,   1.0f,    0.80f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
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
static synaps_dsp_status_t cd_alloc(cd_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)CD_MAX_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* l = (float*)calloc((size_t)cap, sizeof(float));
    float* r = (float*)calloc((size_t)cap, sizeof(float));
    if (!l || !r) { free(l); free(r); return SYNAPS_DSP_ERR_ALLOC; }
    free(inst->dl); free(inst->dr);
    inst->dl = l; inst->dr = r; inst->cap = cap; inst->widx = 0u;
    return SYNAPS_DSP_OK;
}
static void cd_reset_state(cd_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : CD_DEFAULT_SEED;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->lp_l = inst->lp_r = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
    inst->widx = 0u;
    if (inst->dl) memset(inst->dl, 0, (size_t)inst->cap * sizeof(float));
    if (inst->dr) memset(inst->dr, 0, (size_t)inst->cap * sizeof(float));
}
static synaps_dsp_status_t cd_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cd_inst_t* inst = (cd_inst_t*)calloc(1, sizeof(cd_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    if (cd_alloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    cd_reset_state(inst, CD_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
extern "C" void synaps_erase_cd_destroy(const synaps_dsp_instance_t* inst);
static void cd_destroy(synaps_dsp_instance_t* instance) {
    cd_inst_t* inst = (cd_inst_t*)instance;
    if (!inst) return;
    synaps_erase_cd_destroy(instance);
    free(inst->dl); free(inst->dr); free(inst);
}
static synaps_dsp_status_t cd_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    cd_reset_state((cd_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cd_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    cd_inst_t* inst = (cd_inst_t*)instance;
    if (cd_alloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb; cd_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void cd_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const cd_inst_t* inst = (const cd_inst_t*)instance;
    s->audio_inputs = 2u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t cd_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t cd_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t cd_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    cd_inst_t* inst = (cd_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float cd_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const cd_inst_t*)instance)->params[idx];
}
// synaps_dsp_core_per_instance

namespace {
struct cd_process_core_state {
    synaps::dsp::DcBlocker dc_l;
    synaps::dsp::DcBlocker dc_r;
    synaps::dsp::TanhAdaa adaa_l;
    synaps::dsp::TanhAdaa adaa_r;
};
std::unordered_map<const synaps_dsp_instance_t*, cd_process_core_state> g_cd_process_core_map;
} // namespace

static synaps_dsp_status_t cd_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    // synaps_dsp_core_wave2
    synaps::dsp::ScopedFtzdaz _ftz_guard;
    auto& _core_st = g_cd_process_core_map[instance];

    cd_inst_t* _s = (cd_inst_t*)instance;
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
    cd_inst_t* inst = (cd_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    const float* il = (ctx->audio_in && ctx->audio_in[0]) ? ctx->audio_in[0] : NULL;
    const float* ir = (ctx->audio_in && ctx->audio_in[1]) ? ctx->audio_in[1] : il;
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];

    float sc = clampf(CD_TWO_PI * 22.0f * inv_sr, 0.001f, 0.25f);
    float dc_r = expf(-CD_TWO_PI * 20.0f * inv_sr);
    uint32_t cap = inst->cap;

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float t_ms = clampf(inst->smooth[P_TIME_MS], 30.0f, 1400.0f);
        float fb = clampf(inst->smooth[P_FEEDBACK], 0.0f, 0.78f);
        float lp_hz = clampf(inst->smooth[P_LP_HZ], 160.0f, 7500.0f);
        float pp = clampf(inst->smooth[P_PINGPONG], 0.0f, 1.0f);
        float wd = clampf(inst->smooth[P_WET_DRY], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        float in_l = il ? clampf(il[i], -2.0f, 2.0f) : 0.0f;
        float in_r = ir ? clampf(ir[i], -2.0f, 2.0f) : in_l;

        uint32_t ds_l = (uint32_t)clampf((float)sr * t_ms * 0.001f, 32.0f, (float)(cap - 8u));
        uint32_t ds_r = (uint32_t)clampf((float)sr * t_ms * 0.00125f, 32.0f, (float)(cap - 8u));
        float rl = inst->dl[(inst->widx + cap - ds_l) % cap];
        float rr = inst->dr[(inst->widx + cap - ds_r) % cap];

        float fb_l = (1.0f - pp) * rl + pp * rr;
        float fb_r = (1.0f - pp) * rr + pp * rl;

        float fa = clampf(CD_TWO_PI * lp_hz * inv_sr, 0.004f, 0.72f);
        inst->lp_l += fa * (softclip(in_l + fb_l * fb, 0.78f) - inst->lp_l);
        inst->lp_r += fa * (softclip(in_r + fb_r * fb, 0.78f) - inst->lp_r);
        inst->dl[inst->widx] = inst->lp_l;
        inst->dr[inst->widx] = inst->lp_r;
        inst->widx = (inst->widx + 1u) % cap;

        float ml = in_l * (1.0f - wd) + inst->lp_l * wd;
        float mr = in_r * (1.0f - wd) + inst->lp_r * wd;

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
        yl = _core_st.adaa_l.process(yl, 1.05f);
        yr = _core_st.adaa_r.process(yr, 1.05f);
        yl = _core_st.dc_l.process(yl);
        yr = _core_st.dc_r.process(yr);
        ol[i] = yl; orr[i] = yr;
        inst->last_l = yl; inst->last_r = yr;
    }
    return SYNAPS_DSP_OK;
}
extern "C" const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    cd_create, cd_destroy, cd_reset, cd_set_sr, cd_io,
    cd_pcount, cd_pinfo, cd_sparam, cd_gparam, cd_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }

extern "C" __attribute__((visibility("default"))) void synaps_erase_cd_destroy(const synaps_dsp_instance_t* inst) { if (!inst) return; g_cd_process_core_map.erase(inst); }
