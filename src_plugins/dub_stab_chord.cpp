#include "dsp_common.hpp"
using namespace synaps_dsp;

static constexpr ParamSpec kParams[8] = {
    {"cutoff_hz",  "Cutoff",       "Hz", "filter", 80.0f, 12000.0f, 1100.0f, 1.0f,   SYNAPS_DSP_CURVE_LOG},
    {"decay_s",    "Decay",        "s",  "env",    0.02f, 2.5f,     0.28f,   0.005f, SYNAPS_DSP_CURVE_LOG},
    {"drive",      "Drive",        "",   "filter", 0.0f,  1.0f,     0.35f,   0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"mix",        "Mix",          "",   "out",    0.0f,  1.0f,     0.85f,   0.01f,  SYNAPS_DSP_CURVE_LINEAR},
    {"chord_mode", "Chord Voicing","",   "osc",    0.0f,  3.0f,     1.0f,    1.0f,   SYNAPS_DSP_CURVE_LINEAR},
    {"env_amt",    "Filter Env",   "Hz", "filter", 0.0f,  6000.0f,  2200.0f, 10.0f,  SYNAPS_DSP_CURVE_LINEAR},
    {"echo_time",  "Dub Echo Time","s",  "delay",  0.05f, 1.2f,     0.375f,  0.005f, SYNAPS_DSP_CURVE_LINEAR},
    {"echo_fb",    "Dub Feedback", "",   "delay",  0.0f,  0.9f,     0.52f,   0.01f,  SYNAPS_DSP_CURVE_LINEAR},
};

struct synaps_dsp_instance {
    double sr = 44100.0;
    uint32_t max_block = 512;
    uint64_t rng = 0x123456789ABCDEF0ULL;
    float params[8];
    double phase[4]{};
    float base_freq = 130.81f;
    float vel = 0.8f;
    bool gate = false;
    AdEnvelope amp_env, filt_env;
    SvFilter svf_l, svf_r;
    StereoDelay delay;
};

static synaps_dsp_status_t impl_create(double sr, uint32_t max_block, synaps_dsp_instance_t** out) {
    if (!out || sr <= 0.0 || max_block == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = max_block;
    for (int i = 0; i < 8; ++i) inst->params[i] = kParams[i].default_val;
    inst->delay.resize_for_sr(sr, 2.0);
    *out = inst;
    return SYNAPS_DSP_OK;
}
static void impl_destroy(synaps_dsp_instance_t* inst) { delete inst; }
static synaps_dsp_status_t impl_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->rng = seed ? seed : 0xA5A5A5A55A5A5A5AULL;
    std::memset(inst->phase, 0, sizeof(inst->phase));
    inst->amp_env.reset(); inst->filt_env.reset();
    inst->svf_l.reset(); inst->svf_r.reset();
    inst->delay.clear();
    inst->gate = false;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t impl_set_sr(synaps_dsp_instance_t* inst, double sr, uint32_t max_block) {
    if (!inst || sr <= 0.0 || max_block == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr; inst->max_block = max_block;
    inst->delay.resize_for_sr(sr, 2.0);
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

    static const double kVoicings[4][4] = {
        {1.0, 1.189207, 1.498307, 1.781797}, // m7
        {1.0, 1.259921, 1.498307, 1.887749}, // maj7
        {1.0, 1.189207, 1.414214, 1.781797}, // m7b5
        {1.0, 1.498307, 2.0,      2.378414}, // 5+9
    };
    const int mode = std::clamp(static_cast<int>(std::lround(inst->params[4])), 0, 3);
    uint32_t ev_idx = 0;

    for (uint32_t n = 0; n < ctx->num_frames; ++n) {
        apply_events_common(ctx, n, ev_idx, inst->base_freq, inst->vel, inst->gate,
                            inst->amp_env, inst->filt_env, inst->params, 0, -1);

        const double a_env = inst->amp_env.step(sr, 0.004, inst->params[1]);
        const double f_env = inst->filt_env.step(sr, 0.002, std::max(0.04, inst->params[1] * 0.65));
        const double mod0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][n] * 900.0 : 0.0;
        const double mod1 = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][n] * 0.15 : 0.0;

        double l_mix = 0.0, r_mix = 0.0;
        for (int v = 0; v < 4; ++v) {
            const double ratio = kVoicings[mode][v];
            const double dt = (inst->base_freq * ratio) / sr;
            inst->phase[v] += dt;
            if (inst->phase[v] >= 1.0) inst->phase[v] -= 1.0;
            const double saw = (2.0 * inst->phase[v] - 1.0) - polyblep(inst->phase[v], dt);
            const double pan = 0.2 + 0.6 * (static_cast<double>(v) / 3.0);
            l_mix += saw * (1.0 - pan);
            r_mix += saw * pan;
        }
        const float dry_l = sat_tanh(static_cast<float>(l_mix * 0.35 * a_env * inst->vel), 1.0f + inst->params[2] * 3.5f);
        const float dry_r = sat_tanh(static_cast<float>(r_mix * 0.35 * a_env * inst->vel), 1.0f + inst->params[2] * 3.5f);

        const double fc = inst->params[0] + f_env * inst->params[5] + mod0;
        double lp_l, bp_l, hp_l, lp_r, bp_r, hp_r;
        inst->svf_l.step(dry_l, fc, 1.4 + inst->params[2] * 3.0, sr, lp_l, bp_l, hp_l);
        inst->svf_r.step(dry_r, fc, 1.4 + inst->params[2] * 3.0, sr, lp_r, bp_r, hp_r);
        (void)bp_l; (void)hp_l; (void)bp_r; (void)hp_r;

        float wet_l = 0.0f, wet_r = 0.0f;
        inst->delay.process(static_cast<float>(lp_l), static_cast<float>(lp_r), sr,
                            inst->params[6] + mod1, inst->params[7], 0.45, wet_l, wet_r);

        const float mix = inst->params[3];
        out_l[n] = (static_cast<float>(lp_l) * (1.0f - 0.35f * inst->params[7]) + wet_l * 0.55f) * mix;
        out_r[n] = (static_cast<float>(lp_r) * (1.0f - 0.35f * inst->params[7]) + wet_r * 0.55f) * mix;
    }
    for (uint32_t n = 0; n < ctx->num_frames; ++n) {
        out_l[n] = soft_limit(out_l[n], 0.88f);
        out_r[n] = soft_limit(out_r[n], 0.88f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    impl_create, impl_destroy, impl_reset, impl_set_sr, impl_get_io,
    impl_param_count, impl_param_info, impl_set_param, impl_get_param, impl_process
};
extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
