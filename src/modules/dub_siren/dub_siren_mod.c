#include "synaps_dsp.h"
#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DS_TWO_PI (6.28318530717958647692f)
#define DS_DLY_SEC 1.50f
#define DS_DEFAULT_SEED 1337ULL

enum {
    P_BASE_HZ = 0,
    P_LFO_HZ = 1,
    P_LFO_DEPTH = 2,
    P_ECHO_MS = 3,
    P_FEEDBACK = 4,
    P_CUTOFF_HZ = 5,
    P_DRIVE = 6,
    P_LEVEL = 7,
    P_COUNT = 8
};

typedef struct ds_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng;
    float params[P_COUNT];
    float smooth[P_COUNT];
    float carrier_ph;
    float sub_ph;
    float lfo_ph;
    float lfo_sh;
    float env;
    float declick;
    float trig_acc;
    float lp_l;
    float lp_r;
    float* dl;
    float* dr;
    uint32_t cap;
    uint32_t widx;
    float dc_xl;
    float dc_xr;
    float dc_yl;
    float dc_yr;
    float last_l;
    float last_r;
} ds_inst_t;

static const synaps_dsp_param_info_t g_params[P_COUNT] = {
    { 0u, "base_hz",    "Base Hz",    "Hz", "Siren",  45.0f,  520.0f,  130.0f, 1.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 1u, "lfo_hz",     "LFO Rate",   "Hz", "Siren",  0.15f,  18.0f,   2.4f,   0.05f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 2u, "lfo_depth",  "LFO Depth",  "",   "Siren",  0.0f,   1.0f,    0.68f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 3u, "echo_ms",    "Echo Time",  "ms", "Echo",   50.0f,  1200.0f, 360.0f, 5.0f, SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 4u, "feedback",   "Feedback",   "",   "Echo",   0.0f,   0.85f,   0.58f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 5u, "cutoff_hz",  "Filter Hz",  "Hz", "Filter", 180.0f, 6800.0f, 1850.0f,10.0f,SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    { 6u, "drive",      "Drive",      "",   "Siren",  0.0f,   1.0f,    0.45f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 7u, "level",      "Level",      "",   "Output", 0.0f,   1.0f,    0.76f,  0.01f,SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (isnan(v) || isinf(v)) return lo;
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline float wrap2pi(float a) {
    if (!isfinite(a)) return 0.0f;
    float x = fmodf(a, DS_TWO_PI);
    return x < 0.0f ? x + DS_TWO_PI : x;
}

static inline float sat_tanh(float x, float k) {
    float g = 1.0f + k * 3.5f;
    return tanhf(x * g) / tanhf(g > 0.25f ? g : 0.25f);
}

static inline float softclip(float x, float lim) {
    float c = lim > 0.05f ? lim : 0.05f;
    float ax = fabsf(x);
    float k = c * 0.72f;
    if (ax <= k) return x;
    float s = x >= 0.0f ? 1.0f : -1.0f;
    float over = ax - k;
    float span = c - k;
    return s * (k + span * (over / (over + span)));
}

static inline uint64_t sm64(uint64_t* st) {
    uint64_t z = (*st += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rnd01(ds_inst_t* inst) {
    return (float)((sm64(&inst->rng) >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static synaps_dsp_status_t ds_realloc(ds_inst_t* inst, double sr) {
    uint32_t cap = (uint32_t)(sr * (double)DS_DLY_SEC) + 64u;
    if (cap < 16384u) cap = 16384u;
    float* l = (float*)calloc((size_t)cap, sizeof(float));
    float* r = (float*)calloc((size_t)cap, sizeof(float));
    if (!l || !r) { free(l); free(r); return SYNAPS_DSP_ERR_ALLOC; }
    free(inst->dl);
    free(inst->dr);
    inst->dl = l;
    inst->dr = r;
    inst->cap = cap;
    inst->widx = 0u;
    return SYNAPS_DSP_OK;
}

static void ds_reset_state(ds_inst_t* inst, uint64_t seed) {
    inst->seed = seed ? seed : DS_DEFAULT_SEED;
    inst->rng = inst->seed;
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->smooth[i] = inst->params[i];
    inst->carrier_ph = wrap2pi(rnd01(inst) * DS_TWO_PI);
    inst->sub_ph = wrap2pi(rnd01(inst) * DS_TWO_PI);
    inst->lfo_ph = 0.0f;
    inst->lfo_sh = rnd01(inst) * 2.0f - 1.0f;
    inst->env = 0.72f;
    inst->declick = 1.0f;
    inst->trig_acc = 0.0f;
    inst->lp_l = inst->lp_r = 0.0f;
    inst->dc_xl = inst->dc_xr = inst->dc_yl = inst->dc_yr = inst->last_l = inst->last_r = 0.0f;
    inst->widx = 0u;
    if (inst->dl && inst->cap > 0u) memset(inst->dl, 0, (size_t)inst->cap * sizeof(float));
    if (inst->dr && inst->cap > 0u) memset(inst->dr, 0, (size_t)inst->cap * sizeof(float));
}

static void ds_trig(ds_inst_t* inst, float vel) {
    inst->env = 0.35f * inst->env + 0.65f * clampf(0.55f + 0.45f * vel, 0.30f, 1.0f);
    inst->declick = 0.02f;
    inst->lfo_sh = rnd01(inst) * 2.0f - 1.0f;
}

static synaps_dsp_status_t ds_create(double sr, uint32_t mb, synaps_dsp_instance_t** out) {
    if (!out || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    ds_inst_t* inst = (ds_inst_t*)calloc(1, sizeof(ds_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block = mb;
    if (ds_realloc(inst, sr) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < P_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    ds_reset_state(inst, DS_DEFAULT_SEED);
    *out = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void ds_destroy(synaps_dsp_instance_t* instance) {
    ds_inst_t* inst = (ds_inst_t*)instance;
    if (!inst) return;
    free(inst->dl);
    free(inst->dr);
    free(inst);
}

static synaps_dsp_status_t ds_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    ds_reset_state((ds_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ds_set_sr(synaps_dsp_instance_t* instance, double sr, uint32_t mb) {
    if (!instance || !(sr > 0.0) || mb == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    ds_inst_t* inst = (ds_inst_t*)instance;
    if (ds_realloc(inst, sr) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block = mb;
    ds_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void ds_io(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* s) {
    if (!s) return;
    const ds_inst_t* inst = (const ds_inst_t*)instance;
    s->audio_inputs = 0u;
    s->audio_outputs = 2u;
    s->mod_inputs = 4u;
    s->mod_outputs = 0u;
    s->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t ds_pcount(const synaps_dsp_instance_t* i) { (void)i; return P_COUNT; }

static synaps_dsp_status_t ds_pinfo(const synaps_dsp_instance_t* i, uint32_t idx, synaps_dsp_param_info_t* o) {
    (void)i;
    if (!o || idx >= P_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *o = g_params[idx];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t ds_sparam(synaps_dsp_instance_t* instance, uint32_t idx, float v) {
    if (!instance || idx >= P_COUNT || isnan(v) || isinf(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    ds_inst_t* inst = (ds_inst_t*)instance;
    inst->params[idx] = clampf(v, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}

static float ds_gparam(const synaps_dsp_instance_t* instance, uint32_t idx) {
    if (!instance || idx >= P_COUNT) return 0.0f;
    return ((const ds_inst_t*)instance)->params[idx];
}

static synaps_dsp_status_t ds_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1])
        return SYNAPS_DSP_ERR_INVALID_ARG;
    ds_inst_t* inst = (ds_inst_t*)instance;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;
    double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);
    float* ol = ctx->audio_out[0];
    float* orr = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;

    for (uint32_t e = 0u; e < ctx->num_events; ++e) {
        const synaps_dsp_event_t* ev = &ctx->events[e];
        if ((ev->type == SYNAPS_DSP_EVENT_GATE && ev->value > 0.5f) ||
            (ev->type == SYNAPS_DSP_EVENT_NOTE_ON && (ev->data2 > 0 || ev->value > 0.0f))) {
            if (ev->data1 > 0 && ev->data1 < 128) {
                float f = 440.0f * powf(2.0f, ((float)ev->data1 - 69.0f) / 12.0f);
                while (f > 520.0f) f *= 0.5f;
                while (f < 45.0f) f *= 2.0f;
                inst->params[P_BASE_HZ] = clampf(f, 45.0f, 520.0f);
            }
            ds_trig(inst, ev->data2 > 0 ? (float)ev->data2 / 127.0f : 0.85f);
        }
    }

    float sc = clampf(DS_TWO_PI * 25.0f * inv_sr, 0.001f, 0.25f);
    float dc_c = 1.0f - expf(-DS_TWO_PI * 160.0f * inv_sr);
    float dc_r = expf(-DS_TWO_PI * 20.0f * inv_sr);
    uint32_t cap = inst->cap;

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < P_COUNT; ++p)
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * sc;

        float cv0 = m0 ? clampf(m0[i], -1.5f, 1.5f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;

        float base_hz = clampf(inst->smooth[P_BASE_HZ] * powf(2.0f, cv0 * 0.25f), 45.0f, 520.0f);
        float lfo_hz = clampf(inst->smooth[P_LFO_HZ] * (1.0f + 0.4f * cv1), 0.15f, 18.0f);
        float lfo_depth = clampf(inst->smooth[P_LFO_DEPTH], 0.0f, 1.0f);
        float echo_ms = clampf(inst->smooth[P_ECHO_MS], 50.0f, 1200.0f);
        float fb = clampf(inst->smooth[P_FEEDBACK], 0.0f, 0.78f);
        float cut = clampf(inst->smooth[P_CUTOFF_HZ], 180.0f, 6800.0f);
        float drv = clampf(inst->smooth[P_DRIVE], 0.0f, 1.0f);
        float lvl = clampf(inst->smooth[P_LEVEL], 0.0f, 1.0f);

        inst->trig_acc += 1.6f * inv_sr;
        if (inst->trig_acc >= 1.0f) {
            inst->trig_acc -= 1.0f;
            ds_trig(inst, 0.75f + 0.22f * rnd01(inst));
        }
        inst->env *= expf(-inv_sr / 0.28f);
        inst->declick += (1.0f - inst->declick) * dc_c;
        float dcs = inst->declick * inst->declick;

        float prev_lfo = inst->lfo_ph;
        inst->lfo_ph = wrap2pi(inst->lfo_ph + DS_TWO_PI * lfo_hz * inv_sr);
        if (inst->lfo_ph < prev_lfo) inst->lfo_sh = rnd01(inst) * 2.0f - 1.0f;

        float siren_lfo = 0.65f * sinf(inst->lfo_ph) + 0.35f * inst->lfo_sh;
        float pitch_mult = powf(2.0f, siren_lfo * lfo_depth * 1.15f);
        float f_car = clampf(base_hz * pitch_mult, 36.0f, 3600.0f);
        float f_sub = clampf(base_hz * 0.5f, 24.0f, 300.0f);

        inst->carrier_ph = wrap2pi(inst->carrier_ph + DS_TWO_PI * f_car * inv_sr);
        inst->sub_ph = wrap2pi(inst->sub_ph + DS_TWO_PI * f_sub * inv_sr);

        float tri = 2.0f * fabsf(inst->carrier_ph / (float)M_PI - 1.0f) - 1.0f;
        float raw = tri * 0.65f + sinf(inst->carrier_ph) * 0.35f + sinf(inst->sub_ph) * 0.45f;
        float sat = sat_tanh(raw * (0.85f + 0.9f * drv), drv);
        float dry = sat * (0.22f + 0.78f * inst->env) * (0.35f + 0.65f * dcs);

        float fa = clampf(DS_TWO_PI * cut * (0.45f + 0.85f * inst->env + 0.35f * fabsf(siren_lfo) * lfo_depth) * inv_sr, 0.004f, 0.72f);
        inst->lp_l += fa * (dry - inst->lp_l);
        inst->lp_r += fa * (dry * 0.96f - inst->lp_r);

        uint32_t ds_l = (uint32_t)clampf((float)sr * echo_ms * 0.001f, 32.0f, (float)(cap - 8u));
        uint32_t ds_r = (uint32_t)clampf((float)sr * echo_ms * 0.00118f, 32.0f, (float)(cap - 8u));
        float el = inst->dl[(inst->widx + cap - ds_l) % cap];
        float er = inst->dr[(inst->widx + cap - ds_r) % cap];

        float tap_fa = clampf(DS_TWO_PI * clampf(cut * 0.65f, 140.0f, 3800.0f) * inv_sr, 0.003f, 0.60f);
        float next_l = inst->lp_l * 0.68f + er * fb;
        float next_r = inst->lp_r * 0.62f + el * fb;
        inst->dl[inst->widx] = softclip(next_l, 0.80f);
        inst->dr[inst->widx] = softclip(next_r, 0.80f);
        inst->widx = (inst->widx + 1u) % cap;

        float out_l = inst->lp_l * 0.75f + el * 0.55f;
        float out_r = inst->lp_r * 0.75f + er * 0.55f;
        if (tap_fa > 0.0f) {
            out_l = 0.7f * out_l + 0.3f * softclip(out_l, 0.78f);
            out_r = 0.7f * out_r + 0.3f * softclip(out_r, 0.78f);
        }

        float dcl = out_l - inst->dc_xl + dc_r * inst->dc_yl;
        inst->dc_xl = out_l; inst->dc_yl = dcl;
        float dcr = out_r - inst->dc_xr + dc_r * inst->dc_yr;
        inst->dc_xr = out_r; inst->dc_yr = dcr;

        float g = lvl <= 0.005f ? 0.0f : clampf(powf(lvl, 0.80f) * 0.94f, 0.0f, 0.95f);
        float yl = softclip(dcl * g, 0.68f);
        float yr = softclip(dcr * g, 0.68f);
        float max_step = 0.075f;
        float pl = i > 0u ? ol[i - 1u] : inst->last_l;
        float pr = i > 0u ? orr[i - 1u] : inst->last_r;
        yl = clampf(yl, pl - max_step, pl + max_step);
        yr = clampf(yr, pr - max_step, pr + max_step);
        ol[i] = yl;
        orr[i] = yr;
        inst->last_l = yl;
        inst->last_r = yr;
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    ds_create,
    ds_destroy,
    ds_reset,
    ds_set_sr,
    ds_io,
    ds_pcount,
    ds_pinfo,
    ds_sparam,
    ds_gparam,
    ds_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
