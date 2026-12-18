#include "dsp_common.hpp"
using namespace synaps_dsp;

static constexpr ParamSpec kParams[8] = {
    {"cutoff_hz", "Brightness",    "Hz", "filter", 200.0f, 14000.0f, 4200.0f, 1.0f,   SYNAPS_DSP_CURVE_LOG},
    {"decay_s",   "Decay",         "s",  "env",    0.03f,  3.5f,     0.65f,   0.01f,  SYNAPS_DSP_CURVE_LOG},
    {"drive",     "Drive",         "",   "out",    0.0f,   1.0f,     0.15f,   0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"mix",       "Mix",           "",   "out",    0.0f,   1.0f,     0.85f,   0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"fm_index",  "FM Index",      "",   "fm",     0.0f,   12.0f,    3.6f,    0.05f,  SYNAPS_DSP_CURVE_LINEAR},
    {"mod_ratio", "Mod Ratio",     "",   "fm",     0.25f,  8.0f,     2.414f,  0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"fm_decay",  "FM Decay",      "s",  "fm",     0.01f,  2.0f,     0.24f,   0.005f, SYNAPS_DSP_CURVE_LOG},
    {"inharm",    "Inharmonicity", "Hz", "fm",    -200.0f, 200.0f,    24.0f,   0.5f,   SYNAPS_DSP_CURVE_LINEAR},
};

struct synaps_dsp_instance {
    double sr = 44100.0;
    uint32_t max_block = 512;
    uint64_t rng = 0x7777777777777777ULL;
    float params[8];
    double p_car = 0.0, p_mod = 0.0, p_sub = 0.0;
    float base_freq = 440.0f;
    float vel = 0.8f;
    bool gate = false;
    AdEnvelope amp_env, fm_env;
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
    inst->rng = seed ? seed : 0x1111111111111111ULL;
    inst->p_car = inst->p_mod = inst->p_sub = 0.0;
    inst->amp_env.reset(); inst->fm_env.reset();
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
                            inst->amp_env, inst->fm_env, inst->params, 0, -1);

        const double a_env = inst->amp_env.step(sr, 0.001, inst->params[1]);
        const double f_env = inst->fm_env.step(sr, 0.0005, inst->params[6]);

        const double mod0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][n] * 2.0 : 0.0;
        const double idx_fm = std::max(0.0, inst->params[4] + mod0) * f_env;

        const double f_mod = inst->base_freq * inst->params[5] + inst->params[7];
        inst->p_mod += f_mod / sr;
        if (inst->p_mod >= 1.0) inst->p_mod -= 1.0;
        const double mod_sig = std::sin(2.0 * kPi * inst->p_mod);

        inst->p_car += inst->base_freq / sr;
        if (inst->p_car >= 1.0) inst->p_car -= 1.0;
        inst->p_sub += (inst->base_freq * 2.003 + inst->params[7] * 0.5) / sr;
        if (inst->p_sub >= 1.0) inst->p_sub -= 1.0;

        const double car = std::sin(2.0 * kPi * inst->p_car + idx_fm * mod_sig);
        const double over = std::sin(2.0 * kPi * inst->p_sub + idx_fm * 0.45 * mod_sig);
        const float raw_l = sat_tanh(static_cast<float>((0.72 * car + 0.28 * over) * a_env * inst->vel), 1.0f + inst->params[2] * 3.0f);
        const float raw_r = sat_tanh(static_cast<float>((0.68 * car + 0.32 * over) * a_env * inst->vel), 1.0f + inst->params[2] * 3.0f);

        double lp_l, bp_l, hp_l, lp_r, bp_r, hp_r;
        inst->svf_l.step(raw_l, inst->params[0], 1.2, sr, lp_l, bp_l, hp_l);
        inst->svf_r.step(raw_r, inst->params[0] * 1.05, 1.2, sr, lp_r, bp_r, hp_r);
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
