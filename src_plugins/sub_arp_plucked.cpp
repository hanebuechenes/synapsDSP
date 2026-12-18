#include "dsp_common.hpp"
using namespace synaps_dsp;

static constexpr ParamSpec kParams[8] = {
    {"cutoff_hz",  "Cutoff",          "Hz", "filter",    60.0f, 6000.0f, 680.0f, 1.0f,   SYNAPS_DSP_CURVE_LOG},
    {"decay_s",    "Decay",           "s",  "env",       0.02f, 1.2f,    0.16f,  0.005f, SYNAPS_DSP_CURVE_LOG},
    {"drive",      "Drive",           "",   "filter",    0.0f,  1.0f,    0.30f,  0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"mix",        "Mix",             "",   "out",       0.0f,  1.0f,    0.90f,  0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"sub_mix",    "Sub Octave",      "",   "osc",       0.0f,  1.0f,    0.65f,  0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"pitch_drop", "Pitch Drop",      "st", "env",       0.0f,  24.0f,   7.0f,   0.25f,  SYNAPS_DSP_CURVE_LINEAR},
    {"click_amt",  "Click Transient", "",   "transient", 0.0f,  1.0f,    0.35f,  0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"res_q",      "Resonance Q",     "",   "filter",    0.5f,  10.0f,   2.4f,   0.1f,   SYNAPS_DSP_CURVE_LINEAR},
};

struct synaps_dsp_instance {
    double sr = 44100.0;
    uint32_t max_block = 512;
    uint64_t rng = 0x5555555555555555ULL;
    float params[8];
    double p_sub = 0.0, p_oct = 0.0, p_fifth = 0.0;
    float base_freq = 110.0f;
    float vel = 0.85f;
    bool gate = false;
    AdEnvelope amp_env, pitch_env;
    SvFilter svf_l, svf_r;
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
    inst->rng = seed ? seed : 0xCAFEBABECAFEBABEULL;
    inst->p_sub = inst->p_oct = inst->p_fifth = 0.0;
    inst->amp_env.reset(); inst->pitch_env.reset();
    inst->svf_l.reset(); inst->svf_r.reset();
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
    uint32_t ev_idx = 0;

    for (uint32_t n = 0; n < ctx->num_frames; ++n) {
        apply_events_common(ctx, n, ev_idx, inst->base_freq, inst->vel, inst->gate,
                            inst->amp_env, inst->pitch_env, inst->params, 0, 7);

        const double a_env = inst->amp_env.step(sr, 0.0015, inst->params[1]);
        const double p_env = inst->pitch_env.step(sr, 0.0008, 0.035);
        const double f_mult = std::pow(2.0, (p_env * inst->params[5]) / 12.0);
        const double f0 = inst->base_freq * f_mult;

        const double dt_sub = (f0 * 0.5) / sr;
        const double dt_oct = f0 / sr;
        const double dt_5th = (f0 * 1.498307) / sr;

        inst->p_sub += dt_sub; if (inst->p_sub >= 1.0) inst->p_sub -= 1.0;
        inst->p_oct += dt_oct; if (inst->p_oct >= 1.0) inst->p_oct -= 1.0;
        inst->p_fifth += dt_5th; if (inst->p_fifth >= 1.0) inst->p_fifth -= 1.0;

        const double sub_sine = std::sin(2.0 * kPi * inst->p_sub);
        const double oct_saw = (2.0 * inst->p_oct - 1.0) - polyblep(inst->p_oct, dt_oct);
        const double fifth_tri = 1.0 - 4.0 * std::abs(inst->p_fifth - 0.5);
        const float click = noise_bipolar(&inst->rng) * static_cast<float>(p_env * p_env * inst->params[6]);

        const double raw = (sub_sine * inst->params[4] + oct_saw * (1.0 - 0.4 * inst->params[4]) + fifth_tri * 0.25 + click) * a_env * inst->vel;
        const float drv = sat_tanh(static_cast<float>(raw), 1.0f + inst->params[2] * 4.0f);

        const double mod0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][n] * 600.0 : 0.0;
        const double fc = inst->params[0] + p_env * 2800.0 + mod0;
        double lp_l, bp_l, hp_l, lp_r, bp_r, hp_r;
        inst->svf_l.step(drv, fc, inst->params[7], sr, lp_l, bp_l, hp_l);
        inst->svf_r.step(drv * 0.96, fc * 1.03, inst->params[7], sr, lp_r, bp_r, hp_r);
        (void)bp_l; (void)hp_l; (void)bp_r; (void)hp_r;

        out_l[n] = static_cast<float>(lp_l) * inst->params[3];
        out_r[n] = static_cast<float>(lp_r) * inst->params[3];
    }
    for (uint32_t n = 0; n < ctx->num_frames; ++n) {
        out_l[n] = soft_limit(out_l[n], 0.86f);
        out_r[n] = soft_limit(out_r[n], 0.86f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    impl_create, impl_destroy, impl_reset, impl_set_sr, impl_get_io,
    impl_param_count, impl_param_info, impl_set_param, impl_get_param, impl_process
};
extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
