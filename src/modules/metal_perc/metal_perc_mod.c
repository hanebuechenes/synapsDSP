#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define MP_TWO_PI (6.28318530717958647692f)
#define MP_MODES 4u
#define MP_DEFAULT_SEED 1337ULL

enum {
    P_PITCH_HZ = 0, P_INHARMONIC = 1, P_DECAY_MS = 2, P_LP_HZ = 3, P_LEVEL = 4, P_COUNT = 5
};

typedef struct mp_inst {
    double sr; uint32_t max_block; uint64_t seed, rng;
    float params[P_COUNT], smooth[P_COUNT];
    float ph[MP_MODES], env, declick, trig_acc, lp;
    float dc_x, dc_y, dc_xr, dc_yr, last_l, last_r, sub_ph;
} mp_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "pitch_hz",   "Pitch Hz",   "Hz", "Metal",  110.0f, 2400.0f, 520.0f, 1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "inharmonic", "Inharmonic", "",   "Metal",  0.0f,   1.0f,    0.55f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 2u, "decay_ms",   "Decay ms",   "ms", "Env",    12.0f,  750.0f,  140.0f, 2.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 3u, "lp_hz",      "LP Hz",      "Hz", "Filter", 350.0f, 8800.0f, 4400.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.70f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}
static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, MP_TWO_PI);
    return x < 0.0f ? x + MP_TWO_PI : x;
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
static inline float rnd01(mp_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}
static void mp_reset_state(mp_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : MP_DEFAULT_SEED; inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    for (uint32_t m = 0u; m < MP_MODES; ++m) inst->ph[m] = wrap2pi(rnd01(inst) * MP_TWO_PI);
    inst->env = 0.6f; inst->declick = 1.0f; inst->trig_acc = 0.0f; inst->lp = 0.0f;
    inst->dc_x = inst->dc_y = inst->dc_xr = inst->dc_yr = inst->last_l = inst->last_r = inst->sub_ph = 0.0f;
}
static void mp_trig(mp_inst_t* inst, float vel) {
    inst->env = 0.35f * inst->env + 0.65f * clampf(0.55f + 0.45f * vel, 0.25f, 1.0f);
    inst->declick = 0.02f;
}
static synaps_dsp_status_t mp_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    mp_inst_t* inst = (mp_inst_t*)calloc(1, sizeof(mp_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = mb;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    mp_reset_state(inst, MP_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst; return SYNAPS_DSP_OK;
}
static void mp_destroy(synaps_dsp_instance_t* instance) { free(instance); }
static synaps_dsp_status_t mp_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    mp_reset_state((mp_inst_t*)instance, seed); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t mp_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    mp_inst_t* inst = (mp_inst_t*)instance;
    inst->sr = sr; inst->max_block = mb; mp_reset_state(inst, inst->seed); return SYNAPS_DSP_OK;
}
static void mp_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const mp_inst_t* inst = (const mp_inst_t*)instance;
    s->audio_inputs = 0u; s->audio_outputs = 2u; s->mod_inputs = 4u; s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}
static uint32_t mp_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }
static synaps_dsp_status_t mp_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i; if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t mp_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    mp_inst_t* inst = (mp_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float mp_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const mp_inst_t*)instance)->params[idx];
}
static synaps_dsp_status_t mp_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    mp_inst_t* inst = (mp_inst_t*)instance;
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
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f)))
            mp_trig(inst, ev->data2 > 0 ? (float)ev->data2 / 127.0f : 0.8f);
    }

    static const float base_r[MP_MODES] = { 1.0f, 1.41421f, 2.35619f, 3.14159f };
    float sc = clampf(MP_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-MP_TWO_PI * 160.0f * inv_sr);
    float dc_r = expf(-MP_TWO_PI * 20.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;
        float phz = clampf(inst->smooth[P_PITCH_HZ], 110.0f, 2400.0f);
        float inh = clampf(inst->smooth[P_INHARMONIC], 0.0f, 1.0f);
        float dec_s = clampf(inst->smooth[P_DECAY_MS] * 0.001f, 0.012f, 0.75f);
        float lp_hz = clampf(inst->smooth[P_LP_HZ], 350.0f, 8800.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += 2.8f * inv_sr;
        if (inst->trig_acc >= 1.0f) { inst->trig_acc -= 1.0f; mp_trig(inst, 0.72f + 0.25f * rnd01(inst)); }
        inst->env *= expf(-inv_sr / dec_s);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        float sum = 0.0f;
        for (uint32_t m = 0u; m < MP_MODES; ++m) {
            float r = (1.0f - inh) * (float)(m + 1u) + inh * base_r[m];
            float fm = sinf(inst->ph[(m + 1u) % MP_MODES]) * inh * 0.45f;
            inst->ph[m] = wrap2pi(inst->ph[m] + MP_TWO_PI * clampf(phz * r, 40.0f, 9500.0f) * inv_sr);
            sum += sinf(inst->ph[m] + fm) * (0.35f / (float)(m + 1u));
        }
        float fa = clampf(MP_TWO_PI * lp_hz * inv_sr, 0.005f, 0.75f);
        inst->lp += fa * (sum * inst->env * (0.35f + 0.65f * dcs) - inst->lp);

        float dc = inst->lp - inst->dc_x + dc_r * inst->dc_y;
        inst->dc_x = inst->lp; inst->dc_y = dc;
        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.82f) * 0.90f, 0.0f, 0.94f);
        float y = softclip(dc * g, 0.65f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        y = clampf(y, pl - max_step, pl + max_step);
        float mp_base_l = (y);
        float mp_base_r = (clampf(y * 0.96f, pr - max_step, pr + max_step));
        inst->sub_ph += (55.0f * (1.0f + 0.35f * fabsf(mp_base_l))) * inv_sr;
        if (inst->sub_ph >= 1.0f) inst->sub_ph -= floorf(inst->sub_ph);
        float mp_sub = sinf(inst->sub_ph * MP_TWO_PI) * 0.16f;
        const float mp_fold_drive = 1.35f;
        float mp_xl = (mp_base_l + mp_sub) * mp_fold_drive;
        float mp_xr = (mp_base_r - mp_sub * 0.75f) * mp_fold_drive;
        float mp_wl = 0.72f * tanhf(mp_xl) + 0.28f * sinf(mp_xl * 1.5707963f);
        float mp_wr = 0.72f * tanhf(mp_xr) + 0.28f * sinf(mp_xr * 1.5707963f);
        float mp_dl = mp_wl - inst->dc_x + dc_r * inst->dc_y;
        inst->dc_x = mp_wl; inst->dc_y = mp_dl;
        float mp_dr = mp_wr - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = mp_wr; inst->dc_yr = mp_dr;
        ol[i] = mp_dl * 0.85f;
        orr[i] = mp_dr * 0.85f;
        inst->last_l = ol[i]; inst->last_r = orr[i];
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    mp_create, mp_destroy, mp_reset, mp_set_sr, mp_io,
    mp_pcount, mp_pinfo, mp_sparam, mp_gparam, mp_process
};
const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
