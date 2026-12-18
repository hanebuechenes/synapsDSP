#include "dsp_common.hpp"
using namespace synaps_dsp;

static constexpr ParamSpec kParams[8] = {
    {"cutoff_hz", "Cutoff",        "Hz", "filter",  120.0f, 9000.0f, 1900.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG},
    {"decay_s",   "Release/Decay", "s",  "env",     0.05f,  4.0f,    0.95f,   0.01f, SYNAPS_DSP_CURVE_LOG},
    {"drive",     "Drive",         "",   "filter",  0.0f,   1.0f,    0.25f,   0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"mix",       "Mix",           "",   "out",     0.0f,   1.0f,    0.85f,   0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"vowel",     "Vowel Morph",   "",   "formant", 0.0f,   4.0f,    1.4f,    0.05f, SYNAPS_DSP_CURVE_LINEAR},
    {"formant_q", "Formant Q",     "",   "formant", 1.5f,   10.0f,   5.5f,    0.1f,  SYNAPS_DSP_CURVE_LINEAR},
    {"detune",    "Unison Detune", "ct", "osc",     0.0f,   45.0f,   14.0f,   0.5f,  SYNAPS_DSP_CURVE_LINEAR},
    {"lfo_rate",  "LFO Rate",      "Hz", "mod",     0.05f,  8.0f,    0.65f,   0.02f, SYNAPS_DSP_CURVE_LINEAR},
};

struct synaps_dsp_instance {
    double sr = 44100.0;
    uint32_t max_block = 512;
    uint64_t rng = 0x3333333333333333ULL;
    float params[8];
    double p_osc[3]{};
    double lfo_phase = 0.0;
    float base_freq = 220.0f;
    float vel = 0.8f;
    bool gate = false;
    AdEnvelope amp_env, f_env;
    SvFilter f1_l, f2_l, f1_r, f2_r;
    double dc_lp_l = 0.0, dc_lp_r = 0.0;
};

static synaps_dsp_status_t impl_create(double sr, uint32_t max_block, synaps_dsp_instance_t** out) {
    if (!out || sr <= 0.0 || max_block == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = max_block;
    for (int i = 0; i < 8; ++i) inst->params[i] = kParams[i].default_val;
    *out = inst;
    return SYNAPS_DSP_OK;
}
static void impl_destroy(synaps_dsp_instance_t* inst) { delete inst; }
static synaps_dsp_status_t impl_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->rng = seed ? seed : 0x7777777777777777ULL;
    std::memset(inst->p_osc, 0, sizeof(inst->p_osc));
    inst->lfo_phase = 0.0;
    inst->amp_env.reset(); inst->f_env.reset();
    inst->f1_l.reset(); inst->f2_l.reset(); inst->f1_r.reset(); inst->f2_r.reset();
    inst->dc_lp_l = 0.0; inst->dc_lp_r = 0.0;
    inst->gate = false;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t impl_set_sr(synaps_dsp_instance_t* inst, double sr, uint32_t max_block) {
    if (!inst || sr <= 0.0 || max_block == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr; inst->max_block = max_block;
    return SYNAPS_DSP_OK;
}
static void impl_get_io(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out) {
    if (!out) return;
    *out = {0, 2, 2, 0, inst ? inst->max_block : 512};
}
static uint32_t impl_param_count(const synaps_dsp_instance_t*) { return 8; }
static synaps_dsp_status_t impl_param_info(const synaps_dsp_instance_t*, uint32_t idx, synaps_dsp_param_info_t* out) {
    return fill_param_info(kParams, idx, out);
}
static synaps_dsp_status_t impl_set_param(synaps_dsp_instance_t* inst, uint32_t idx, float val) {
    if (!inst || idx >= 8) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[idx] = std::clamp(val, kParams[idx].min_val, kParams[idx].max_val);
    return SYNAPS_DSP_OK;
}
static float impl_get_param(const synaps_dsp_instance_t* inst, uint32_t idx) {
    return (inst && idx < 8) ? inst->params[idx] : 0.0f;
}
static synaps_dsp_status_t impl_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst || !ctx || !ctx->audio_out || ctx->num_frames == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* out_l = ctx->audio_out[0];
    float* out_r = ctx->audio_out[1] ? ctx->audio_out[1] : ctx->audio_out[0];
    const double sr = ctx->sample_rate > 0.0 ? ctx->sample_rate : inst->sr;

    // Formant tables (a, e, i, o, u)
    static const double kF1[5] = {730.0, 530.0, 270.0, 570.0, 300.0};
    static const double kF2[5] = {1090.0, 1840.0, 2290.0, 840.0, 870.0};
    uint32_t ev_idx = 0;

    for (uint32_t n = 0; n < ctx->num_frames; ++n) {
        apply_events_common(ctx, n, ev_idx, inst->base_freq, inst->vel, inst->gate,
                            inst->amp_env, inst->f_env, inst->params, 0, 5);

        const double env = inst->amp_env.step(sr, 0.06, inst->params[1]);
        (void)inst->f_env.step(sr, 0.08, inst->params[1]);

        inst->lfo_phase += inst->params[7] / sr;
        if (inst->lfo_phase >= 1.0) inst->lfo_phase -= 1.0;
        const double lfo = std::sin(2.0 * kPi * inst->lfo_phase);

        const double det_ratio = std::pow(2.0, inst->params[6] / 1200.0);
        const double ratios[3] = {1.0 / det_ratio, 1.0, det_ratio};
        double mix_l = 0.0, mix_r = 0.0;
        for (int v = 0; v < 3; ++v) {
            const double dt = (inst->base_freq * ratios[v]) / sr;
            inst->p_osc[v] += dt;
            if (inst->p_osc[v] >= 1.0) inst->p_osc[v] -= 1.0;
            const double saw = (2.0 * inst->p_osc[v] - 1.0) - polyblep(inst->p_osc[v], dt);
            const double w = (v == 0) ? 0.75 : (v == 1 ? 0.5 : 0.25);
            mix_l += saw * w;
            mix_r += saw * (1.0 - w);
        }

        const double mod0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][n] * 1.2 : 0.0;
        const double v_pos = std::clamp(static_cast<double>(inst->params[4]) + lfo * 0.4 + mod0, 0.0, 3.999);
        const int i0 = static_cast<int>(v_pos);
        const double frac = v_pos - i0;
        const double f1 = (1.0 - frac) * kF1[i0] + frac * kF1[i0 + 1];
        const double f2 = (1.0 - frac) * kF2[i0] + frac * kF2[i0 + 1];

        const float src_l = sat_tanh(static_cast<float>(mix_l * 0.45 * env * inst->vel), 1.0f + inst->params[2] * 2.5f);
        const float src_r = sat_tanh(static_cast<float>(mix_r * 0.45 * env * inst->vel), 1.0f + inst->params[2] * 2.5f);

        double lp1, bp1l, hp1, lp2, bp2l, hp2;
        double lp1r, bp1r, hp1r, lp2r, bp2r, hp2r;
        inst->f1_l.step(src_l, f1, inst->params[5], sr, lp1, bp1l, hp1);
        inst->f2_l.step(src_l, f2, inst->params[5], sr, lp2, bp2l, hp2);
        inst->f1_r.step(src_r, f1 * 1.02, inst->params[5], sr, lp1r, bp1r, hp1r);
        inst->f2_r.step(src_r, f2 * 0.98, inst->params[5], sr, lp2r, bp2r, hp2r);
        (void)lp1; (void)hp1; (void)lp2; (void)hp2;
        (void)lp1r; (void)hp1r; (void)lp2r; (void)hp2r;

        const double form_l = 0.65 * bp1l + 0.55 * bp2l;
        const double form_r = 0.65 * bp1r + 0.55 * bp2r;
        out_l[n] = static_cast<float>(0.35 * src_l + 0.85 * form_l) * inst->params[3];
        out_r[n] = static_cast<float>(0.35 * src_r + 0.85 * form_r) * inst->params[3];
    }
    const double dc_a = std::exp(-2.0 * 3.14159265358979323846 * 12.0 / sr);
    for (uint32_t n = 0; n < ctx->num_frames; ++n) {
        const double xl = static_cast<double>(out_l[n]);
        const double xr = static_cast<double>(out_r[n]);
        inst->dc_lp_l = xl + dc_a * (inst->dc_lp_l - xl);
        inst->dc_lp_r = xr + dc_a * (inst->dc_lp_r - xr);
        out_l[n] = soft_limit(static_cast<float>(xl - inst->dc_lp_l), 0.88f);
        out_r[n] = soft_limit(static_cast<float>(xr - inst->dc_lp_r), 0.88f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    impl_create, impl_destroy, impl_reset, impl_set_sr, impl_get_io,
    impl_param_count, impl_param_info, impl_set_param, impl_get_param, impl_process
};
extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
