#include "dsp_common.hpp"
using namespace synaps_dsp;

static constexpr ParamSpec kParams[8] = {
    {"cutoff_hz",    "Damp Cutoff",    "Hz", "body",      400.0f, 12000.0f, 3600.0f, 1.0f,  SYNAPS_DSP_CURVE_LOG},
    {"decay_s",      "Sustain Decay",  "s",  "resonator", 0.05f,  3.0f,     0.75f,   0.01f, SYNAPS_DSP_CURVE_LOG},
    {"drive",        "Excite Drive",   "",   "excite",    0.0f,   1.0f,     0.35f,   0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"mix",          "Mix",            "",   "out",       0.0f,   1.0f,     0.88f,   0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"damping",      "String Damp",    "",   "resonator", 0.05f,  0.95f,    0.45f,   0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"pick_pos",     "Pick Position",  "",   "excite",    0.05f,  0.95f,    0.32f,   0.01f, SYNAPS_DSP_CURVE_LINEAR},
    {"body_res",     "Body Resonance", "",   "body",      0.5f,   8.0f,     2.8f,    0.1f,  SYNAPS_DSP_CURVE_LINEAR},
    {"phase_spread", "Phase Spread",   "ms", "stereo",    0.0f,   25.0f,    6.5f,    0.25f, SYNAPS_DSP_CURVE_LINEAR},
};

struct synaps_dsp_instance {
    double sr = 44100.0;
    uint32_t max_block = 512;
    uint64_t rng = 0x9999999999999999ULL;
    float params[8];
    std::vector<float> line_l, line_r;
    size_t idx_l = 0, idx_r = 0;
    float lp_l = 0.0f, lp_r = 0.0f;
    int burst_left = 0;
    float base_freq = 330.0f;
    float vel = 0.85f;
    bool gate = false;
    AdEnvelope exc_env, body_env;
    SvFilter body_l, body_r;

    void resize_lines(double sr_in) {
        const size_t n = std::max<size_t>(2048, static_cast<size_t>(sr_in * 0.25) + 16);
        line_l.assign(n, 0.0f);
        line_r.assign(n, 0.0f);
        idx_l = idx_r = 0;
        lp_l = lp_r = 0.0f;
    }
};

static synaps_dsp_status_t impl_create(double sr, uint32_t max_block, synaps_dsp_instance_t** out) {
    if (!out || sr <= 0.0 || max_block == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* inst = new (std::nothrow) synaps_dsp_instance();
    if (!inst) return SYNAPS_DSP_ERR_ALLOC;
    inst->sr = sr; inst->max_block = max_block;
    for (int i = 0; i < 8; ++i) inst->params[i] = kParams[i].default_val;
    inst->resize_lines(sr);
    *out = inst;
    return SYNAPS_DSP_OK;
}
static void impl_destroy(synaps_dsp_instance_t* inst) { delete inst; }
static synaps_dsp_status_t impl_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->rng = seed ? seed : 0x2222222222222222ULL;
    inst->resize_lines(inst->sr);
    inst->exc_env.reset(); inst->body_env.reset();
    inst->body_l.reset(); inst->body_r.reset();
    inst->burst_left = 0;
    inst->gate = false;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t impl_set_sr(synaps_dsp_instance_t* inst, double sr, uint32_t max_block) {
    if (!inst || sr <= 0.0 || max_block == 0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = sr; inst->max_block = max_block;
    inst->resize_lines(sr);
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
        const float prev_freq = inst->base_freq;
        const bool prev_gate = inst->gate;
        apply_events_common(ctx, n, ev_idx, inst->base_freq, inst->vel, inst->gate,
                            inst->exc_env, inst->body_env, inst->params, 0, 6);
        if ((inst->gate && !prev_gate) || (inst->base_freq != prev_freq && inst->gate)) {
            const double period = sr / std::max(40.0, static_cast<double>(inst->base_freq));
            inst->burst_left = std::clamp(static_cast<int>(period * (0.3 + inst->params[5])), 8, 512);
        }

        const double e_env = inst->exc_env.step(sr, 0.0005, 0.015);
        const double b_env = inst->body_env.step(sr, 0.002, inst->params[1]);
        float excite = 0.0f;
        if (inst->burst_left > 0) {
            const float n_sig = noise_bipolar(&inst->rng);
            const float comb = std::sin(2.0 * kPi * inst->params[5] * inst->burst_left);
            excite = sat_tanh(n_sig * (0.6f + 0.4f * comb) * inst->vel, 1.0f + inst->params[2] * 3.0f) * static_cast<float>(e_env);
            --inst->burst_left;
        }

        const size_t n_buf = inst->line_l.size();
        const double spread_samples = (inst->params[7] * 0.001) * sr;
        const double base_delay = sr / std::max(40.0, static_cast<double>(inst->base_freq));
        const size_t d_l = std::clamp<size_t>(static_cast<size_t>(base_delay), 2, n_buf - 2);
        const size_t d_r = std::clamp<size_t>(static_cast<size_t>(base_delay + spread_samples), 2, n_buf - 2);

        const float y_l = inst->line_l[(inst->idx_l + n_buf - d_l) % n_buf];
        const float y_r = inst->line_r[(inst->idx_r + n_buf - d_r) % n_buf];

        const float damp_a = std::clamp(inst->params[4], 0.05f, 0.92f);
        inst->lp_l = (1.0f - damp_a) * y_l + damp_a * inst->lp_l;
        inst->lp_r = (1.0f - damp_a) * y_r + damp_a * inst->lp_r;

        const float fb_gain = std::clamp(0.96f + 0.035f * (1.0f - damp_a), 0.92f, 0.994f);
        inst->line_l[inst->idx_l] = std::tanh(excite + fb_gain * inst->lp_l);
        inst->line_r[inst->idx_r] = std::tanh(excite * 0.9f + fb_gain * inst->lp_r);
        inst->idx_l = (inst->idx_l + 1) % n_buf;
        inst->idx_r = (inst->idx_r + 1) % n_buf;

        const double mod0 = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][n] * 900.0 : 0.0;
        double lp_b, bp_b, hp_b, lp_br, bp_br, hp_br;
        inst->body_l.step(inst->line_l[(inst->idx_l + n_buf - 1) % n_buf], inst->params[0] + mod0, inst->params[6], sr, lp_b, bp_b, hp_b);
        inst->body_r.step(inst->line_r[(inst->idx_r + n_buf - 1) % n_buf], (inst->params[0] + mod0) * 1.04, inst->params[6], sr, lp_br, bp_br, hp_br);
        (void)hp_b; (void)hp_br;

        const float mix = inst->params[3];
        out_l[n] = static_cast<float>((1.15 * lp_b + 0.75 * bp_b) * (0.55 + 0.45 * b_env)) * std::min(1.0f, mix * 1.15f);
        out_r[n] = static_cast<float>((1.15 * lp_br + 0.75 * bp_br) * (0.55 + 0.45 * b_env)) * std::min(1.0f, mix * 1.15f);
    }
    for (uint32_t n = 0; n < ctx->num_frames; ++n) {
        out_l[n] = soft_limit(out_l[n], 0.92f);
        out_r[n] = soft_limit(out_r[n], 0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api = {
    SYNAPS_DSP_ABI_VERSION_MAJOR, SYNAPS_DSP_ABI_VERSION_MINOR,
    impl_create, impl_destroy, impl_reset, impl_set_sr, impl_get_io,
    impl_param_count, impl_param_info, impl_set_param, impl_get_param, impl_process
};
extern "C" SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void) { return &g_api; }
