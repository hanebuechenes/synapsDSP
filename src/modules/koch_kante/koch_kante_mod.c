#include "synaps_dsp.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define KK_TWO_PI 6.28318530717958647692f
#define KK_DEFAULT_SEED 1337ULL
#define KK_MAX_ROOM_SEC 3.40f
#define KK_VOICES 4u

typedef enum kk_param_idx {
    PARAM_BASE_HZ = 0,
    PARAM_STAGES,
    PARAM_MORPH,
    PARAM_EVOLUTION,
    PARAM_EDGE_AMT,
    PARAM_FRACTAL_SPLIT,
    PARAM_DETUNE_AMT,
    PARAM_LP_CUTOFF,
    PARAM_ECHO_FB,
    PARAM_ROOM_DEPTH,
    PARAM_AZIMUTH_3D,
    PARAM_ELEVATION_3D,
    PARAM_STEREO_W,
    PARAM_LEVEL,
    PARAM_COUNT
} kk_param_idx_t;

typedef struct kk_voice {
    float ph;
    float sub_ph;
    float drift_ph;
    float lp_state;
    float pan;
} kk_voice_t;

typedef struct kk_inst {
    double sr;
    uint32_t max_block;
    uint64_t seed;
    uint64_t rng_state;

    float params[PARAM_COUNT];
    float smooth[PARAM_COUNT];

    kk_voice_t voices[KK_VOICES];
    float morph_ph_slow;
    float morph_ph_mid;

    float* room_l;
    float* room_r;
    uint32_t room_len;
    uint32_t room_idx;

    float hall_lp_l;
    float hall_lp_r;
    float out_lp_l;
    float out_lp_r;
    float dc_x_l;
    float dc_x_r;
    float dc_y_l;
    float dc_y_r;
} kk_inst_t;

static const synaps_dsp_param_info_t g_params[PARAM_COUNT] = {
    {  0u, "base_hz",       "Base Hz",       "Hz", "Core",   45.0f,  440.0f,  130.0f, 0.5f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  1u, "stages",        "Stages",        "",   "Koch",    1.0f,    4.0f,    3.0f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  2u, "morph",         "Morph",         "",   "Koch",    0.0f,    1.0f,    0.50f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  3u, "evolution",     "Evolution",     "",   "Koch",    0.0f,    1.0f,    0.28f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  4u, "edge_amt",      "Edge Amt",      "",   "Koch",    0.0f,    1.0f,    0.52f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  5u, "fractal_split", "Fractal Split", "",   "Koch",    0.0f,    1.0f,    0.45f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  6u, "detune_amt",    "Detune Amt",    "",   "Core",    0.0f,    1.0f,    0.38f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  7u, "lp_cutoff",     "LP Cutoff",     "Hz", "Filter",260.0f, 8500.0f, 3100.0f, 5.0f,  SYNAPS_DSP_CURVE_LOG,    SYNAPS_DSP_PARAM_NONE },
    {  8u, "echo_fb",       "Echo FB",       "",   "Space",   0.0f,    0.85f,   0.48f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    {  9u, "room_depth",    "Room Depth",    "",   "Space",   0.0f,    1.0f,    0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 10u, "azimuth_3d",    "Azimuth 3D",    "",   "3D",     -1.0f,    1.0f,    0.0f,  0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 11u, "elevation_3d",  "Elevation 3D",  "",   "3D",     -1.0f,    1.0f,    0.20f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 12u, "stereo_w",      "Stereo W",      "",   "Space",   0.0f,    1.0f,    0.88f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE },
    { 13u, "level",         "Level",         "",   "Output",  0.0f,    1.0f,    0.72f, 0.01f, SYNAPS_DSP_CURVE_LINEAR, SYNAPS_DSP_PARAM_NONE }
};

static inline float clampf(float v, float lo, float hi) {
    if (!isfinite(v)) return lo;
    if (v < lo) return lo;
    if (v > hi) return hi;
    return v;
}

static inline float wrap01f(float x) {
    if (!isfinite(x)) return 0.0f;
    float r = fmodf(x, 1.0f);
    return (r < 0.0f) ? (r + 1.0f) : r;
}

static inline float soft_clip(float x, float lim) {
    if (!isfinite(x)) return 0.0f;
    float c = (lim > 0.05f) ? lim : 0.05f;
    return tanhf(x / c) * c;
}

static inline uint64_t splitmix64_next(uint64_t* state) {
    uint64_t z = (*state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline float rng01(kk_inst_t* inst) {
    uint64_t r = splitmix64_next(&inst->rng_state);
    return (float)((r >> 40) & 0x00ffffffULL) / 16777216.0f;
}

static inline float tap_read_interp(const float* buf, uint32_t len, uint32_t write_idx, float delay_samples) {
    if (!buf || len < 8u) return 0.0f;
    float d = clampf(delay_samples, 1.0f, (float)(len - 4u));
    uint32_t d0 = (uint32_t)d;
    float frac = d - (float)d0;
    uint32_t i0 = (write_idx + len - d0) % len;
    uint32_t i1 = (i0 + len - 1u) % len;
    return buf[i0] + (buf[i1] - buf[i0]) * frac;
}

/* Selbstähnliche Koch-Kanten-Faltung ohne harte Sprünge */
static inline float koch_edge_fold(float x, float stages_eff, float edge_amt, float split_amt) {
    float y = soft_clip(x, 1.0f);
    int s_count = (int)floorf(stages_eff + 0.5f);
    if (s_count < 1) s_count = 1;
    if (s_count > 4) s_count = 4;
    float frac_s = clampf(stages_eff - (float)(s_count - 1), 0.0f, 1.0f);

    for (int s = 0; s < s_count; ++s) {
        float drive = 1.15f + 0.35f * edge_amt + 0.25f * split_amt * (float)s;
        float folded = sinf(y * drive * 1.5707963f + 0.35f * split_amt * sinf(y * 3.1415926f));
        float blend = (s == s_count - 1) ? (0.45f + 0.55f * frac_s) : 1.0f;
        y = y * (1.0f - 0.55f * blend) + folded * (0.55f * blend);
    }
    return soft_clip(y, 0.92f);
}

static synaps_dsp_status_t kk_realloc_room(kk_inst_t* inst, double sr) {
    uint32_t len = (uint32_t)(sr * (double)KK_MAX_ROOM_SEC) + 256u;
    if (len < 65536u) len = 65536u;
    float* rl = (float*)calloc((size_t)len, sizeof(float));
    float* rr = (float*)calloc((size_t)len, sizeof(float));
    if (!rl || !rr) {
        free(rl);
        free(rr);
        return SYNAPS_DSP_ERR_ALLOC;
    }
    free(inst->room_l);
    free(inst->room_r);
    inst->room_l = rl;
    inst->room_r = rr;
    inst->room_len = len;
    inst->room_idx = 0u;
    return SYNAPS_DSP_OK;
}

static void kk_reset_state(kk_inst_t* inst, uint64_t seed) {
    inst->seed = (seed != 0ULL) ? seed : KK_DEFAULT_SEED;
    inst->rng_state = inst->seed;
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) {
        inst->smooth[i] = inst->params[i];
    }
    static const float pans[KK_VOICES] = { -0.78f, -0.26f, 0.26f, 0.78f };
    for (uint32_t v = 0u; v < KK_VOICES; ++v) {
        inst->voices[v].ph = rng01(inst);
        inst->voices[v].sub_ph = rng01(inst);
        inst->voices[v].drift_ph = rng01(inst);
        inst->voices[v].lp_state = 0.0f;
        inst->voices[v].pan = pans[v];
    }
    inst->morph_ph_slow = rng01(inst);
    inst->morph_ph_mid  = rng01(inst);
    inst->hall_lp_l = inst->hall_lp_r = 0.0f;
    inst->out_lp_l  = inst->out_lp_r  = 0.0f;
    inst->dc_x_l = inst->dc_x_r = inst->dc_y_l = inst->dc_y_r = 0.0f;
    inst->room_idx = 0u;
    if (inst->room_l && inst->room_len > 0u) memset(inst->room_l, 0, (size_t)inst->room_len * sizeof(float));
    if (inst->room_r && inst->room_len > 0u) memset(inst->room_r, 0, (size_t)inst->room_len * sizeof(float));
}

static synaps_dsp_status_t kk_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_instance) {
    if (!out_instance || !(sample_rate > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    kk_inst_t* inst = (kk_inst_t*)calloc(1, sizeof(kk_inst_t));
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    if (kk_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) { free(inst); return SYNAPS_DSP_ERR_ALLOC; }
    for (uint32_t i = 0u; i < PARAM_COUNT; ++i) inst->params[i] = g_params[i].default_val;
    kk_reset_state(inst, KK_DEFAULT_SEED);
    *out_instance = (synaps_dsp_instance_t*)inst;
    return SYNAPS_DSP_OK;
}

static void kk_destroy(synaps_dsp_instance_t* instance) {
    kk_inst_t* inst = (kk_inst_t*)instance;
    if (!inst) return;
    free(inst->room_l);
    free(inst->room_r);
    free(inst);
}

static synaps_dsp_status_t kk_reset(synaps_dsp_instance_t* instance, uint64_t seed) {
    if (!instance) return SYNAPS_DSP_ERR_INVALID_ARG;
    kk_reset_state((kk_inst_t*)instance, seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t kk_set_sample_rate(synaps_dsp_instance_t* instance, double sample_rate, uint32_t max_block_size) {
    if (!instance || !(sample_rate > 0.0) || max_block_size == 0u) return SYNAPS_DSP_ERR_INVALID_ARG;
    kk_inst_t* inst = (kk_inst_t*)instance;
    if (kk_realloc_room(inst, sample_rate) != SYNAPS_DSP_OK) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sample_rate;
    inst->max_block = max_block_size;
    kk_reset_state(inst, inst->seed);
    return SYNAPS_DSP_OK;
}

static void kk_get_io_spec(const synaps_dsp_instance_t* instance, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    const kk_inst_t* inst = (const kk_inst_t*)instance;
    out_spec->audio_inputs = 0u;
    out_spec->audio_outputs = 2u;
    out_spec->mod_inputs = 4u;
    out_spec->mod_outputs = 0u;
    out_spec->max_block_size = inst ? inst->max_block : 256u;
}

static uint32_t kk_get_param_count(const synaps_dsp_instance_t* instance) { (void)instance; return PARAM_COUNT; }

static synaps_dsp_status_t kk_get_param_info(const synaps_dsp_instance_t* instance, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)instance;
    if (!out_info || index >= PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    *out_info = g_params[index];
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t kk_set_param(synaps_dsp_instance_t* instance, uint32_t index, float value) {
    if (!instance || index >= PARAM_COUNT || !isfinite(value)) return SYNAPS_DSP_ERR_INVALID_ARG;
    kk_inst_t* inst = (kk_inst_t*)instance;
    inst->params[index] = clampf(value, g_params[index].min_val, g_params[index].max_val);
    return SYNAPS_DSP_OK;
}

static float kk_get_param(const synaps_dsp_instance_t* instance, uint32_t index) {
    if (!instance || index >= PARAM_COUNT) return 0.0f;
    return ((const kk_inst_t*)instance)->params[index];
}

static synaps_dsp_status_t kk_process(synaps_dsp_instance_t* instance, const synaps_dsp_process_ctx_t* ctx) {
    if (!instance || !ctx || !ctx->audio_out || !ctx->audio_out[0] || !ctx->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    kk_inst_t* inst = (kk_inst_t*)instance;
    uint32_t frames = ctx->num_frames;
    if (frames == 0u) return SYNAPS_DSP_OK;

    double sr = (ctx->sample_rate > 0.0) ? ctx->sample_rate : inst->sr;
    if (!(sr > 0.0)) sr = 48000.0;
    float inv_sr = (float)(1.0 / sr);

    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1];
    const float* m0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0] : NULL;
    const float* m1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1] : NULL;
    const float* m2 = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2] : NULL;
    const float* m3 = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3] : NULL;

    float smooth_coeff = clampf(KK_TWO_PI * 4.0f * inv_sr, 0.0001f, 0.04f);
    float dc_r = expf(-KK_TWO_PI * 24.0f * inv_sr);
    uint32_t room_len = inst->room_len;

    static const float ratios[KK_VOICES] = { 1.0f, 1.333333f, 1.498307f, 2.0f };

    for (uint32_t i = 0u; i < frames; ++i) {
        for (uint32_t p = 0u; p < PARAM_COUNT; ++p) {
            inst->smooth[p] += (inst->params[p] - inst->smooth[p]) * smooth_coeff;
        }

        float cv0 = m0 ? clampf(m0[i], -1.0f, 1.0f) : 0.0f;
        float cv1 = m1 ? clampf(m1[i], -1.0f, 1.0f) : 0.0f;
        float cv2 = m2 ? clampf(m2[i], -1.0f, 1.0f) : 0.0f;
        float cv3 = m3 ? clampf(m3[i], -1.0f, 1.0f) : 0.0f;

        float base_hz   = clampf(inst->smooth[PARAM_BASE_HZ] * powf(2.0f, cv0 * 0.25f), 45.0f, 440.0f);
        float stages    = clampf(inst->smooth[PARAM_STAGES] + cv1 * 0.75f, 1.0f, 4.0f);
        float morph     = clampf(inst->smooth[PARAM_MORPH] + cv1 * 0.20f, 0.0f, 1.0f);
        float evo       = clampf(inst->smooth[PARAM_EVOLUTION] + cv1 * 0.15f, 0.0f, 1.0f);
        float edge_amt  = clampf(inst->smooth[PARAM_EDGE_AMT] + cv2 * 0.20f, 0.0f, 1.0f);
        float split_amt = clampf(inst->smooth[PARAM_FRACTAL_SPLIT] + cv2 * 0.15f, 0.0f, 1.0f);
        float detune    = clampf(inst->smooth[PARAM_DETUNE_AMT], 0.0f, 1.0f);
        float lp_hz     = clampf(inst->smooth[PARAM_LP_CUTOFF] * (1.0f + cv2 * 0.25f), 260.0f, 8500.0f);
        float echo_fb   = clampf(inst->smooth[PARAM_ECHO_FB] + cv3 * 0.12f, 0.0f, 0.84f);
        float depth     = clampf(inst->smooth[PARAM_ROOM_DEPTH] + cv3 * 0.15f, 0.0f, 1.0f);
        float az_3d     = clampf(inst->smooth[PARAM_AZIMUTH_3D], -1.0f, 1.0f);
        float el_3d     = clampf(inst->smooth[PARAM_ELEVATION_3D], -1.0f, 1.0f);
        float stereo_w  = clampf(inst->smooth[PARAM_STEREO_W], 0.0f, 1.0f);
        float level     = clampf(inst->smooth[PARAM_LEVEL], 0.0f, 1.0f);

        inst->morph_ph_slow = wrap01f(inst->morph_ph_slow + (0.005f + 0.03f * evo) * inv_sr);
        inst->morph_ph_mid  = wrap01f(inst->morph_ph_mid  + (0.017f + 0.08f * evo) * inv_sr);
        float m_slow = 0.5f + 0.5f * sinf(inst->morph_ph_slow * KK_TWO_PI);
        float m_mid  = 0.5f + 0.5f * sinf(inst->morph_ph_mid  * KK_TWO_PI);
        float morph_eff = clampf(morph * 0.65f + m_slow * 0.25f + m_mid * 0.10f, 0.0f, 1.0f);

        float dry_l = 0.0f, dry_r = 0.0f;
        for (uint32_t v = 0u; v < KK_VOICES; ++v) {
            kk_voice_t* vc = &inst->voices[v];
            vc->drift_ph = wrap01f(vc->drift_ph + (0.02f + 0.09f * evo + 0.02f * (float)v) * inv_sr);
            float drift = sinf(vc->drift_ph * KK_TWO_PI) * detune * 0.025f;
            float f_v = clampf(base_hz * ratios[v] * (1.0f + drift), 35.0f, 4200.0f);

            vc->ph = wrap01f(vc->ph + f_v * inv_sr);
            vc->sub_ph = wrap01f(vc->sub_ph + (f_v * 0.5f) * inv_sr);

            float core = sinf(vc->ph * KK_TWO_PI) * 0.72f + sinf(vc->sub_ph * KK_TWO_PI) * 0.28f;
            float folded = koch_edge_fold(core, stages, edge_amt, split_amt);

            float lp_a = clampf(KK_TWO_PI * (lp_hz * (0.45f + 0.75f * morph_eff)) * inv_sr, 0.005f, 0.65f);
            vc->lp_state += lp_a * (folded - vc->lp_state);

            float pan_eff = clampf(vc->pan + az_3d * 0.35f, -0.95f, 0.95f);
            float gl = cosf((pan_eff * 0.5f + 0.5f) * (float)M_PI * 0.5f);
            float gr = sinf((pan_eff * 0.5f + 0.5f) * (float)M_PI * 0.5f);
            float vg = 0.34f / (float)(1u + (v >> 1));
            dry_l += vc->lp_state * gl * vg;
            dry_r += vc->lp_state * gr * vg;
        }

        /* Koch-Mehrraum ohne 0.5s-Echo-Takt: versetzte Taps + Allpass-Verteilung */
        float d_base = (float)sr * (0.031f + 0.075f * depth + 0.019f * fabsf(el_3d));
        float t1 = tap_read_interp(inst->room_l, room_len, inst->room_idx, d_base * 1.000f);
        float t2 = tap_read_interp(inst->room_r, room_len, inst->room_idx, d_base * 1.414f);
        float t3 = tap_read_interp(inst->room_l, room_len, inst->room_idx, d_base * 2.236f);
        float t4 = tap_read_interp(inst->room_r, room_len, inst->room_idx, d_base * 3.162f);
        float t5 = tap_read_interp(inst->room_l, room_len, inst->room_idx, d_base * 4.472f);
        float t6 = tap_read_interp(inst->room_r, room_len, inst->room_idx, d_base * 5.745f);

        float hall_l = (t1 * 0.24f + t3 * 0.22f + t5 * 0.20f + t2 * 0.17f + t4 * 0.17f);
        float hall_r = (t2 * 0.24f + t4 * 0.22f + t6 * 0.20f + t1 * 0.17f + t3 * 0.17f);

        /* Einfache Allpass-Schleierung gegen diskrete Echos */
        float ap_g = 0.42f + 0.18f * morph_eff;
        float ap_l = -ap_g * hall_l + inst->hall_lp_l;
        float ap_r = -ap_g * hall_r + inst->hall_lp_r;
        float h_a = clampf(KK_TWO_PI * (620.0f + 2100.0f * morph_eff) * inv_sr, 0.004f, 0.30f);
        inst->hall_lp_l += h_a * (hall_l + ap_g * ap_l - inst->hall_lp_l);
        inst->hall_lp_r += h_a * (hall_r + ap_g * ap_r - inst->hall_lp_r);
        hall_l = ap_l * 0.55f + inst->hall_lp_l * 0.45f;
        hall_r = ap_r * 0.55f + inst->hall_lp_r * 0.45f;

        float fb_eff = 0.0f;
        float room_in_l = soft_clip(dry_l * 0.55f + hall_r * fb_eff * 0.65f + hall_l * fb_eff * 0.35f, 0.82f);
        float room_in_r = soft_clip(dry_r * 0.55f + hall_l * fb_eff * 0.65f + hall_r * fb_eff * 0.35f, 0.82f);
        inst->room_l[inst->room_idx] = room_in_l;
        inst->room_r[inst->room_idx] = room_in_r;
        inst->room_idx = (inst->room_idx + 1u) % room_len;

        float wet = 0.0f;
        float mix_l = dry_l * (1.0f - 0.28f * wet) + hall_l * wet;
        float mix_r = dry_r * (1.0f - 0.28f * wet) + hall_r * wet;

        float mid = 0.5f * (mix_l + mix_r);
        float side = 0.5f * (mix_l - mix_r) * (0.35f + 1.25f * stereo_w);
        float st_l = mid + side;
        float st_r = mid - side;

        float out_a = clampf(KK_TWO_PI * lp_hz * inv_sr, 0.01f, 0.90f);
        inst->out_lp_l += out_a * (st_l - inst->out_lp_l);
        inst->out_lp_r += out_a * (st_r - inst->out_lp_r);

        float xl = inst->out_lp_l * (0.50f + 0.90f * level);
        float xr = inst->out_lp_r * (0.50f + 0.90f * level);
        float yl = xl - inst->dc_x_l + dc_r * inst->dc_y_l;
        float yr = xr - inst->dc_x_r + dc_r * inst->dc_y_r;
        inst->dc_x_l = xl; inst->dc_y_l = yl;
        inst->dc_x_r = xr; inst->dc_y_r = yr;

        out_l[i] = soft_clip(yl, 0.90f);
        out_r[i] = soft_clip(yr, 0.90f);
    }
    return SYNAPS_DSP_OK;
}

static const synaps_dsp_api_t g_kk_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    kk_create,
    kk_destroy,
    kk_reset,
    kk_set_sample_rate,
    kk_get_io_spec,
    kk_get_param_count,
    kk_get_param_info,
    kk_set_param,
    kk_get_param,
    kk_process
};

const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &g_kk_api;
}
