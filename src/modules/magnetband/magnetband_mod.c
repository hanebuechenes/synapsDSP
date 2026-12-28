#include "synaps_dsp.h"
#include <math.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef MB_TWO_PI
#define MB_TWO_PI 6.28318530717958647692f
#endif

#define MB_TANK_SEC 4.5f
#define MB_AP_TAPS 4u
#define MB_DEFAULT_SEED 1337ULL

typedef enum mb_param_idx {
    PARAM_TONE_HZ = 0,
    PARAM_WOW_FLT,
    PARAM_FLUTTER_SPD,
    PARAM_SAT_DRIVE,
    PARAM_HISS_LP,
    PARAM_HISS_AMT,
    PARAM_TAPE_STAGE,
    PARAM_SPLICE,
    PARAM_DRIFT,
    PARAM_LOOP_FB,
    PARAM_LOOP_SP,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} mb_param_idx_t;

struct synaps_dsp_instance {
    double sr;
    uint32_t max_block_size;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    float ph_fund;
    float ph_fund_r;
    float ph_fifth;
    float ph_oct;
    float wow_ph;
    float flt_ph;
    float drift_ph;
    float splice_ph;

    float hiss_lp_l, hiss_lp_r;
    float hiss_hp_l, hiss_hp_r;
    float tone_lp_l, tone_lp_r;

    float* tank_l;
    float* tank_r;
    uint32_t tank_cap;
    uint32_t tank_idx;
    float tank_lp_l, tank_lp_r;

    float* ap_l[MB_AP_TAPS];
    float* ap_r[MB_AP_TAPS];
    uint32_t ap_cap[MB_AP_TAPS];
    uint32_t ap_idx[MB_AP_TAPS];

    float dc1_xl, dc1_xr, dc1_yl, dc1_yr;
    float dc2_xl, dc2_xr, dc2_yl, dc2_yr;
    float prev_l, prev_r;
};

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "tone_hz",     "Tone Hz",     "Hz", "Tape",   65.0f,  440.0f, 130.0f,  1.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "wow_flt",     "Wow Flt",     "",   "Tape",    0.0f,    1.0f,   0.48f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "flutter_spd", "Flutter Spd", "",   "Tape",    0.0f,    1.0f,   0.46f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "sat_drive",   "Sat Drive",   "",   "Tape",    0.0f,    1.0f,   0.52f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "hiss_lp",     "Hiss LP",     "Hz", "Filter", 400.0f, 4200.0f, 2100.0f, 10.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  5u, "hiss_amt",    "Hiss Amt",    "",   "Tape",    0.0f,    1.0f,   0.42f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "tape_stage",  "Tape Stage",  "",   "Tape",    0.0f,    3.0f,   1.0f,   1.0f,  SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "splice",      "Splice",      "",   "Tape",    0.0f,    1.0f,   0.25f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  8u, "drift",       "Drift",       "",   "Tape",    0.0f,    1.0f,   0.35f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "loop_fb",     "Loop FB",     "",   "Loop",    0.0f,    1.0f,   0.40f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "loop_sp",     "Loop Sp",     "",   "Loop",    0.0f,    1.0f,   0.62f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "stereo_w",    "Stereo W",    "",   "Space",   0.0f,    1.0f,   0.75f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 12u, "level",       "Level",       "",   "Output",  0.0f,    1.0f,   0.74f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    return (v < lo) ? lo : (v > hi) ? hi : v;
}

static inline float flush_denormal(float x) {
    return (fabsf(x) < 1e-20f) ? 0.0f : x;
}

static inline float wrap01(float x) {
    x -= floorf(x);
    return (x < 0.0f) ? (x + 1.0f) : x;
}

static uint64_t xorshift64(uint64_t* s) {
    uint64_t x = *s ? *s : 0x9E3779B97F4A7C15ULL;
    x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    *s = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static inline float rng_unit(uint64_t* s) {
    return (float)((xorshift64(s) >> 40) & 0xFFFFFFu) / 16777216.0f;
}

static inline float rng_signed(uint64_t* s) {
    return rng_unit(s) * 2.0f - 1.0f;
}

static void mb_free_space(synaps_dsp_instance_t* inst) {
    free(inst->tank_l);
    free(inst->tank_r);
    inst->tank_l = inst->tank_r = NULL;
    inst->tank_cap = 0u;
    for (uint32_t t = 0u; t < MB_AP_TAPS; ++t) {
        free(inst->ap_l[t]);
        free(inst->ap_r[t]);
        inst->ap_l[t] = inst->ap_r[t] = NULL;
        inst->ap_cap[t] = 0u;
        inst->ap_idx[t] = 0u;
    }
}

static void mb_alloc_space(synaps_dsp_instance_t* inst, double sr) {
    mb_free_space(inst);
    uint32_t tcap = (uint32_t)(sr * (double)MB_TANK_SEC) + 64u;
    if (tcap < 512u) tcap = 512u;
    inst->tank_l = (float*)calloc(tcap, sizeof(float));
    inst->tank_r = (float*)calloc(tcap, sizeof(float));
    inst->tank_cap = (inst->tank_l && inst->tank_r) ? tcap : 0u;
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    const float ms_l[MB_AP_TAPS] = { 14.3f, 25.7f, 41.9f, 68.3f };
    const float ms_r[MB_AP_TAPS] = { 20.3f, 33.7f, 54.1f, 82.9f };
    for (uint32_t t = 0u; t < MB_AP_TAPS; ++t) {
        uint32_t cl = (uint32_t)(sr * (double)ms_l[t] * 0.001) + 8u;
        uint32_t cr = (uint32_t)(sr * (double)ms_r[t] * 0.001) + 8u;
        if (cl < 32u) cl = 32u;
        if (cr < 32u) cr = 32u;
        inst->ap_l[t] = (float*)calloc(cl, sizeof(float));
        inst->ap_r[t] = (float*)calloc(cr, sizeof(float));
        inst->ap_cap[t] = (inst->ap_l[t] && inst->ap_r[t]) ? ((cl < cr) ? cl : cr) : 0u;
        inst->ap_idx[t] = 0u;
    }
}

static synaps_dsp_status_t mb_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->seed = (seed != 0ULL) ? seed : MB_DEFAULT_SEED;
    inst->rng_state = inst->seed ^ 0xA24BAED4963EE407ULL;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->smooth[i] = inst->params[i];

    inst->ph_fund = rng_unit(&inst->rng_state);
    inst->ph_fifth = rng_unit(&inst->rng_state);
    inst->ph_oct = rng_unit(&inst->rng_state);
    inst->wow_ph = rng_unit(&inst->rng_state);
    inst->flt_ph = rng_unit(&inst->rng_state);
    inst->drift_ph = rng_unit(&inst->rng_state);
    inst->splice_ph = rng_unit(&inst->rng_state);

    inst->hiss_lp_l = inst->hiss_lp_r = 0.0f;
    inst->hiss_hp_l = inst->hiss_hp_r = 0.0f;
    inst->tone_lp_l = inst->tone_lp_r = 0.0f;

    if (inst->tank_l && inst->tank_cap > 0u) memset(inst->tank_l, 0, inst->tank_cap * sizeof(float));
    if (inst->tank_r && inst->tank_cap > 0u) memset(inst->tank_r, 0, inst->tank_cap * sizeof(float));
    inst->tank_idx = 0u;
    inst->tank_lp_l = inst->tank_lp_r = 0.0f;

    for (uint32_t t = 0u; t < MB_AP_TAPS; ++t) {
        if (inst->ap_l[t] && inst->ap_cap[t] > 0u) memset(inst->ap_l[t], 0, inst->ap_cap[t] * sizeof(float));
        if (inst->ap_r[t] && inst->ap_cap[t] > 0u) memset(inst->ap_r[t], 0, inst->ap_cap[t] * sizeof(float));
        inst->ap_idx[t] = 0u;
    }

    inst->dc1_xl = inst->dc1_xr = inst->dc1_yl = inst->dc1_yr = 0.0f;
    inst->dc2_xl = inst->dc2_xr = inst->dc2_yl = inst->dc2_yr = 0.0f;
    inst->prev_l = inst->prev_r = 0.0f;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t mb_create(double sr, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    synaps_dsp_instance_t* inst = (synaps_dsp_instance_t*)calloc(1, sizeof(synaps_dsp_instance_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    mb_alloc_space(inst, sr);
    mb_reset(inst, MB_DEFAULT_SEED);
    *out_inst = inst;
    return SYNAPS_DSP_OK;
}

static void mb_destroy(synaps_dsp_instance_t* inst) {
    if (!inst) return;
    mb_free_space(inst);
    free(inst);
}

static synaps_dsp_status_t mb_set_sample_rate(synaps_dsp_instance_t* inst, double sr, uint32_t max_block_size) {
    if (!inst || !(sr > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr;
    inst->max_block_size = max_block_size;
    mb_alloc_space(inst, sr);
    return SYNAPS_DSP_OK;
}

static uint32_t mb_get_param_count(const synaps_dsp_instance_t* inst) { (void)inst; return PARAM_COUNT; }
static synaps_dsp_status_t mb_get_param_info(const synaps_dsp_instance_t* inst, uint32_t idx, synaps_dsp_param_info_t* out) {
    (void)inst;
    if (!out || idx >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out = g_params[idx];
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t mb_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= PARAM_COUNT || isnan(val) || isinf(val)) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = clampf(val, g_params[idx].min_val, g_params[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float mb_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (!inst || idx >= PARAM_COUNT) ? 0.0f : inst->params[idx];
}
static void mb_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    (void)inst;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->audio_inputs = 0u;
    out->audio_outputs = 2u;
    out->mod_inputs = 4u;
    out->mod_outputs = 0u;
}

static inline float mb_ap_step(float* buf, uint32_t cap, uint32_t* idx, float x, float g) {
    if (!buf || cap < 4u) return x;
    uint32_t i = *idx;
    float d = buf[i];
    float v = x + g * d;
    buf[i] = flush_denormal(v);
    *idx = (i + 1u) % cap;
    return flush_denormal(d - g * v);
}

static synaps_dsp_status_t mb_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    uint32_t n = ctx->num_frames;
    if (n == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float smooth_a = clampf(MB_TWO_PI * 1.4f * inv_sr, 0.00003f, 0.02f);
    float dc1_r = expf(-MB_TWO_PI * 14.0f * inv_sr);
    float dc2_r = expf(-MB_TWO_PI * 5.0f * inv_sr);

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_a;

        float mod_pitch = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float mod_rate  = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float mod_timb  = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float mod_space = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float tone_hz = clampf(inst->smooth[PARAM_TONE_HZ] * powf(2.0f, mod_pitch * 0.6f), 65.0f, 440.0f);
        float wow_n   = clampf(inst->smooth[PARAM_WOW_FLT] + 0.2f * mod_rate, 0.0f, 1.0f);
        float flt_n   = clampf(inst->smooth[PARAM_FLUTTER_SPD] + 0.2f * mod_rate, 0.0f, 1.0f);
        float drive_n = clampf(inst->smooth[PARAM_SAT_DRIVE] + 0.2f * mod_timb, 0.0f, 1.0f);
        float hiss_lp = clampf(inst->smooth[PARAM_HISS_LP] * powf(2.0f, mod_timb * 0.5f), 400.0f, 4200.0f);
        float hiss_n  = clampf(inst->smooth[PARAM_HISS_AMT], 0.0f, 1.0f);
        uint32_t stage = (uint32_t)clampf(floorf(inst->smooth[PARAM_TAPE_STAGE] + 0.5f), 0.0f, 3.0f);
        float splice_n = clampf(inst->smooth[PARAM_SPLICE], 0.0f, 1.0f);
        float drift_n  = clampf(inst->smooth[PARAM_DRIFT], 0.0f, 1.0f);
        float fb_n     = clampf(inst->smooth[PARAM_LOOP_FB], 0.0f, 1.0f);
        float sp_n     = clampf(inst->smooth[PARAM_LOOP_SP] + 0.2f * mod_space, 0.0f, 1.0f);
        float width_n  = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level_n  = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        /* Verlaengerte Schwingungszeiraeume fuer Wow, Drift & Splice */
        inst->wow_ph    = wrap01(inst->wow_ph    + (0.045f + 0.24f * wow_n) * inv_sr);
        inst->flt_ph    = wrap01(inst->flt_ph    + (1.10f  + 4.20f * flt_n) * inv_sr);
        inst->drift_ph  = wrap01(inst->drift_ph  + (0.0025f + 0.016f * drift_n) * inv_sr);
        inst->splice_ph = wrap01(inst->splice_ph + (0.022f + 0.16f * splice_n) * inv_sr);

        float wow = sinf(inst->wow_ph * MB_TWO_PI) * 0.030f * wow_n;
        float flt = sinf(inst->flt_ph * MB_TWO_PI) * 0.006f * flt_n;
        float drf = sinf(inst->drift_ph * MB_TWO_PI) * 0.022f * drift_n;
        float pitch_mul_l = 1.0f + wow + flt + drf;
        float pitch_mul_r = 1.0f + 0.94f * wow - 0.85f * flt - 0.72f * drf;

        float splice_env = 0.5f + 0.5f * sinf(inst->splice_ph * MB_TWO_PI);
        float splice_gate = 1.0f - splice_n * 0.24f * powf(splice_env, 4.0f);

        inst->ph_fund   = wrap01(inst->ph_fund   + (tone_hz * 0.5f * pitch_mul_l) * inv_sr);
        inst->ph_fund_r = wrap01(inst->ph_fund_r + (tone_hz * 0.5f * pitch_mul_r) * inv_sr);
        inst->ph_fifth  = wrap01(inst->ph_fifth  + (tone_hz * 0.75f * (0.5f * (pitch_mul_l + pitch_mul_r))) * inv_sr);
        inst->ph_oct    = wrap01(inst->ph_oct    + (tone_hz * pitch_mul_r) * inv_sr);

        float stage_harm = 0.10f + 0.06f * (float)stage;
        float core_l = sinf(inst->ph_fund * MB_TWO_PI) * 0.42f
                     + sinf(inst->ph_fifth * MB_TWO_PI) * (0.12f + 0.04f * (float)(stage % 2u))
                     + sinf(inst->ph_oct * MB_TWO_PI) * stage_harm;
        float core_r = sinf(inst->ph_fund_r * MB_TWO_PI) * 0.42f
                     + sinf(inst->ph_fifth * MB_TWO_PI + 0.18f) * (0.12f + 0.04f * (float)(stage % 2u))
                     + sinf(inst->ph_oct * MB_TWO_PI + 0.27f) * stage_harm;

        float sat_k = 0.85f + drive_n * (1.25f + 0.35f * (float)stage);
        float tape_l = tanhf(core_l * sat_k * (1.0f + 0.08f * drf)) * splice_gate;
        float tape_r = tanhf(core_r * sat_k * (1.0f - 0.08f * drf)) * splice_gate;

        /* Bandrauschen deutlich entschaerft */
        float nl = rng_signed(&inst->rng_state);
        float nr = rng_signed(&inst->rng_state);
        float lp_a = clampf(MB_TWO_PI * (hiss_lp * 0.55f) * inv_sr, 0.0015f, 0.25f);
        float hp_a = clampf(MB_TWO_PI * 160.0f * inv_sr, 0.0008f, 0.12f);
        inst->hiss_lp_l = flush_denormal(inst->hiss_lp_l + lp_a * (nl - inst->hiss_lp_l));
        inst->hiss_lp_r = flush_denormal(inst->hiss_lp_r + lp_a * (nr - inst->hiss_lp_r));
        inst->hiss_hp_l = flush_denormal(inst->hiss_hp_l + hp_a * (inst->hiss_lp_l - inst->hiss_hp_l));
        inst->hiss_hp_r = flush_denormal(inst->hiss_hp_r + hp_a * (inst->hiss_lp_r - inst->hiss_hp_r));
        float h_gain = hiss_n * 0.035f * splice_gate;
        float sl = tape_l + (inst->hiss_lp_l - inst->hiss_hp_l) * h_gain;
        float sr_ch = tape_r + (inst->hiss_lp_r - inst->hiss_hp_r) * h_gain;

        /* Diffusor + Loop-Tank */
        float apl = sl, apr = sr_ch;
        const float ap_g[MB_AP_TAPS] = { 0.48f, 0.44f, 0.40f, 0.36f };
        for (uint32_t t = 0u; t < MB_AP_TAPS; ++t) {
            apl = mb_ap_step(inst->ap_l[t], inst->ap_cap[t], &inst->ap_idx[t], apl, ap_g[t]);
            apr = mb_ap_step(inst->ap_r[t], inst->ap_cap[t], &inst->ap_idx[t], apr, ap_g[t]);
        }

        float wet_l = 0.0f, wet_r = 0.0f;
        if (inst->tank_l && inst->tank_r && inst->tank_cap > 64u) {
            uint32_t cap = inst->tank_cap;
            uint32_t dl = (uint32_t)clampf((float)sr * (0.28f + 1.90f * sp_n + 0.05f * drf * 20.0f), 24.0f, (float)(cap - 8u));
            uint32_t dr = (uint32_t)clampf((float)sr * (0.44f + 2.30f * sp_n - 0.05f * drf * 20.0f), 24.0f, (float)(cap - 8u));
            float tl = inst->tank_l[(inst->tank_idx + cap - dl) % cap];
            float tr = inst->tank_r[(inst->tank_idx + cap - dr) % cap];
            float damp_a = clampf(MB_TWO_PI * (hiss_lp * 0.35f) * inv_sr, 0.0018f, 0.16f);
            inst->tank_lp_l = flush_denormal(inst->tank_lp_l + damp_a * (tl - inst->tank_lp_l));
            inst->tank_lp_r = flush_denormal(inst->tank_lp_r + damp_a * (tr - inst->tank_lp_r));
            float fb = clampf(fb_n * 0.44f, 0.0f, 0.48f);
            inst->tank_l[inst->tank_idx] = tanhf((apl * 0.65f + inst->tank_lp_r * fb) * 0.85f);
            inst->tank_r[inst->tank_idx] = tanhf((apr * 0.65f + inst->tank_lp_l * fb) * 0.85f);
            inst->tank_idx = (inst->tank_idx + 1u) % cap;
            wet_l = inst->tank_lp_l;
            wet_r = inst->tank_lp_r;
        }

        float wet_mix = clampf(0.18f + 0.42f * sp_n, 0.0f, 0.60f);
        float ml = (sl * 0.72f + apl * 0.28f) * (1.0f - 0.16f * wet_mix) + wet_l * wet_mix;
        float mr = (sr_ch * 0.72f + apr * 0.28f) * (1.0f - 0.16f * wet_mix) + wet_r * wet_mix;

        float morph_lfo = 0.5f + 0.5f * sinf(inst->drift_ph * MB_TWO_PI + 1.1f);
        float width = 0.85f + 0.55f * width_n * (0.55f + 0.45f * morph_lfo);
        float mid = 0.5f * (ml + mr);
        float side = 0.5f * (ml - mr) * width;
        ml = mid + side;
        mr = mid - side;

        float d1l = flush_denormal(ml - inst->dc1_xl + dc1_r * inst->dc1_yl);
        inst->dc1_xl = ml; inst->dc1_yl = d1l;
        float d1r = flush_denormal(mr - inst->dc1_xr + dc1_r * inst->dc1_yr);
        inst->dc1_xr = mr; inst->dc1_yr = d1r;

        float d2l = flush_denormal(d1l - inst->dc2_xl + dc2_r * inst->dc2_yl);
        inst->dc2_xl = d1l; inst->dc2_yl = d2l;
        float d2r = flush_denormal(d1r - inst->dc2_xr + dc2_r * inst->dc2_yr);
        inst->dc2_xr = d1r; inst->dc2_yr = d2r;

        float gain = (level_n <= 0.005f) ? 0.0f : (powf(level_n, 0.78f) * 0.68f);
        float yl = tanhf(d2l * gain);
        float yr = tanhf(d2r * gain);

        const float max_slew = 0.25f;
        yl = inst->prev_l + clampf(yl - inst->prev_l, -max_slew, max_slew);
        yr = inst->prev_r + clampf(yr - inst->prev_r, -max_slew, max_slew);
        inst->prev_l = yl; inst->prev_r = yr;

        out_l[i] = clampf(yl, -0.98f, 0.98f);
        out_r[i] = clampf(yr, -0.98f, 0.98f);
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    mb_create, mb_destroy, mb_reset, mb_set_sample_rate,
    mb_get_io_spec, mb_get_param_count, mb_get_param_info,
    mb_set_param, mb_get_param, mb_process
};

SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
