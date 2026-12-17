#include "../deep_drums/deep_drum_common.h"

#include <array>
#include <cstdio>
#include <new>

struct synaps_dsp_instance {
    float sr = 48000.0f;
    uint32_t max_block = 4096;
    synaps_deep_drums::Rng rng{};

    enum ParamId {
        PARAM_NOTE = 0,
        PARAM_DECAY,
        PARAM_METAL,
        PARAM_NOISE,
        PARAM_HPF,
        PARAM_LPF,
        PARAM_INHARM,
        PARAM_LEVEL,
        PARAM_COUNT
    };

    std::array<float, PARAM_COUNT> params = {
        72.0f, 0.22f, 0.55f, 0.65f, 0.55f, 0.75f, 0.40f, 0.80f
    };

    float pitch_cv = 0.0f;
    float velocity = 0.85f;
    bool gate_high = false;

    std::array<double, 6> phases = {0.0, 0.0, 0.0, 0.0, 0.0, 0.0};
    float env = 0.0f;
    float declick_env = 1.0f;
    float lp_state = 0.0f;
    float hp_lp_state = 0.0f;
    float out_lp_state = 0.0f;

    void retrigger(float vel) {
        velocity = std::clamp(vel, 0.05f, 1.0f);
        env = 1.0f;
        declick_env = 0.05f;
    }

    static float clamp_p(uint32_t idx, float v) {
        if (!std::isfinite(v)) return 0.0f;
        if (idx == PARAM_NOTE) return std::clamp(v, 0.0f, 127.0f);
        if (idx == PARAM_LEVEL) return std::clamp(v, 0.0f, 1.5f);
        return std::clamp(v, 0.0f, 1.0f);
    }

    void reset_state(uint64_t seed) {
        rng.seed(seed);
        phases.fill(0.0);
        env = 0.0f;
        lp_state = 0.0f;
        hp_lp_state = 0.0f;
        out_lp_state = 0.0f;
        pitch_cv = 0.0f;
        gate_high = false;
    }

    void handle_events(const synaps_dsp_process_ctx_t* ctx) {
        if (!ctx || !ctx->events || ctx->num_events == 0) return;
        for (uint32_t i = 0; i < ctx->num_events; ++i) {
            const auto& ev = ctx->events[i];
            switch (ev.type) {
                case SYNAPS_DSP_EVENT_NOTE_ON:
                    if (ev.data2 > 0) {
                        params[PARAM_NOTE] = std::clamp(static_cast<float>(ev.data1), 0.0f, 127.0f);
                        gate_high = true;
                        retrigger(static_cast<float>(ev.data2) / 127.0f);
                    } else {
                        gate_high = false;
                    }
                    break;
                case SYNAPS_DSP_EVENT_NOTE_OFF:
                    gate_high = false;
                    break;
                case SYNAPS_DSP_EVENT_GATE: {
                    const bool high = (ev.value > 0.5f) || (ev.data2 > 0);
                    if (high && !gate_high) {
                        retrigger((ev.value > 0.0f) ? ev.value : 0.85f);
                    }
                    gate_high = high;
                    break;
                }
                case SYNAPS_DSP_EVENT_PITCH_CV:
                    if (std::isfinite(ev.value)) {
                        pitch_cv = std::clamp(ev.value, -48.0f, 48.0f);
                    }
                    break;
                case SYNAPS_DSP_EVENT_CC:
                    if (ev.data1 >= 0 && static_cast<uint32_t>(ev.data1) < PARAM_COUNT) {
                        const uint32_t p = static_cast<uint32_t>(ev.data1);
                        params[p] = clamp_p(p, ev.value);
                    }
                    break;
                default:
                    break;
            }
        }
    }

    synaps_dsp_status_t process(const synaps_dsp_process_ctx_t* ctx) {
        using synaps_deep_drums::kTwoPi;
        using synaps_deep_drums::midi_to_hz;
        using synaps_deep_drums::soft_sat;
        using synaps_deep_drums::write_mono_to_outputs;

        if (!ctx || !ctx->audio_out || ctx->num_frames == 0) {
            return SYNAPS_DSP_ERR_INVALID_ARG;
        }
        float* out_l = ctx->audio_out[0];
        float* out_r = ctx->audio_out[1];
        if (!out_l) return SYNAPS_DSP_ERR_INVALID_ARG;

        const float eff_sr = (ctx->sample_rate > 0.0) ? static_cast<float>(ctx->sample_rate) : sr;
        handle_events(ctx);

        const float mod_note = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][0] * 12.0f : 0.0f;
        const float mod_dec = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][0] : 0.0f;
        const float mod_hpf = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][0] : 0.0f;
        const float mod_metal = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][0] : 0.0f;

        const float base_hz = midi_to_hz(params[PARAM_NOTE] + pitch_cv + mod_note);
        const float dec_norm = std::clamp(params[PARAM_DECAY] + mod_dec, 0.0f, 1.0f);
        const float hpf_norm = std::clamp(params[PARAM_HPF] + mod_hpf, 0.0f, 1.0f);
        const float metal_amt = std::clamp(params[PARAM_METAL] + mod_metal, 0.0f, 1.0f);
        const float noise_amt = params[PARAM_NOISE];

        const float tau_s = 0.012f + std::pow(dec_norm, 2.1f) * 0.75f;
        const float env_coeff = std::exp(-1.0f / (tau_s * eff_sr));
        const float declick_coeff = 1.0f - std::exp(-1.0f / (0.002f * eff_sr));

        const float hpf_hz = 1200.0f * std::pow(2.0f, hpf_norm * 3.2f);
        const float hp_lp_alpha = std::clamp(1.0f - std::exp(-kTwoPi * hpf_hz / eff_sr), 0.02f, 0.95f);

        const float lpf_hz = 2500.0f * std::pow(2.0f, params[PARAM_LPF] * 2.5f);
        const float out_lp_alpha = std::clamp(1.0f - std::exp(-kTwoPi * lpf_hz / eff_sr), 0.05f, 0.98f);

        static constexpr float kRatios[6] = {1.0f, 1.342f, 1.573f, 1.891f, 2.217f, 2.743f};
        const float spread = 1.0f + params[PARAM_INHARM] * 0.22f;
        const float gain = params[PARAM_LEVEL] * velocity;

        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            float metal_sum = 0.0f;
            for (int o = 0; o < 6; ++o) {
                const float ratio = kRatios[o] * (1.0f + (static_cast<float>(o) - 2.5f) * 0.04f * (spread - 1.0f));
                const float f = base_hz * ratio;
                phases[o] += static_cast<double>(f) / static_cast<double>(eff_sr);
                if (phases[o] >= 1.0) phases[o] -= std::floor(phases[o]);
                metal_sum += (phases[o] < 0.5) ? 0.25f : -0.25f;
            }
            metal_sum *= (1.0f / 6.0f);

            const float w = rng.next_unit();
            lp_state += 0.35f * (w - lp_state);
            const float raw = metal_sum * metal_amt + lp_state * noise_amt;

            hp_lp_state += hp_lp_alpha * (raw - hp_lp_state);
            const float hp = raw - hp_lp_state;

            out_lp_state += out_lp_alpha * (hp - out_lp_state);
            declick_env += declick_coeff * (1.0f - declick_env);
            const float s = soft_sat(out_lp_state * env * declick_env, 0.15f);
            write_mono_to_outputs(s, gain, out_l, out_r, i);

            env *= env_coeff;
        }

        return SYNAPS_DSP_OK;
    }
};

namespace {

static synaps_dsp_status_t api_create(double sample_rate, uint32_t max_block_size, synaps_dsp_instance_t** out_inst) {
    if (!out_inst || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* d = new (std::nothrow) synaps_dsp_instance();
    if (!d) return SYNAPS_DSP_ERR_ALLOC;
    d->sr = static_cast<float>(sample_rate);
    d->max_block = (max_block_size > 0) ? max_block_size : 4096;
    d->reset_state(0x9E3779B97F4A7C15ULL);
    *out_inst = d;
    return SYNAPS_DSP_OK;
}

static void api_destroy(synaps_dsp_instance_t* inst) {
    delete inst;
}

static synaps_dsp_status_t api_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->reset_state(seed);
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t api_set_sample_rate(synaps_dsp_instance_t* inst, double sample_rate, uint32_t max_block_size) {
    if (!inst || sample_rate <= 0.0) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->sr = static_cast<float>(sample_rate);
    if (max_block_size > 0) inst->max_block = max_block_size;
    return SYNAPS_DSP_OK;
}

static void api_get_io_spec(const synaps_dsp_instance_t* inst, synaps_dsp_io_spec_t* out_spec) {
    if (!out_spec) return;
    out_spec->audio_inputs = 0;
    out_spec->audio_outputs = 2;
    out_spec->mod_inputs = 4;
    out_spec->mod_outputs = 0;
    out_spec->max_block_size = inst ? inst->max_block : 4096;
}

static uint32_t api_get_param_count(const synaps_dsp_instance_t* inst) {
    (void)inst;
    return synaps_dsp_instance::PARAM_COUNT;
}

static synaps_dsp_status_t api_get_param_info(const synaps_dsp_instance_t* inst, uint32_t index, synaps_dsp_param_info_t* out_info) {
    (void)inst;
    if (!out_info || index >= synaps_dsp_instance::PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    static const char* const kIds[synaps_dsp_instance::PARAM_COUNT] = {
        "note", "decay", "metal", "noise", "hpf", "lpf", "inharm", "level"
    };
    static const char* const kUnits[synaps_dsp_instance::PARAM_COUNT] = {
        "midi", "", "", "", "", "", "", ""
    };
    static const float kMin[synaps_dsp_instance::PARAM_COUNT] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    static const float kMax[synaps_dsp_instance::PARAM_COUNT] = {127.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.5f};
    static const float kDef[synaps_dsp_instance::PARAM_COUNT] = {72.0f, 0.22f, 0.55f, 0.65f, 0.55f, 0.75f, 0.40f, 0.80f};
    static const float kStep[synaps_dsp_instance::PARAM_COUNT] = {1.0f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f};

    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    std::snprintf(out_info->id, sizeof(out_info->id), "%s", kIds[index]);
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", kIds[index]);
    std::snprintf(out_info->unit, sizeof(out_info->unit), "%s", kUnits[index]);
    std::snprintf(out_info->group, sizeof(out_info->group), "%s", "deep_hat");
    out_info->min_val = kMin[index];
    out_info->max_val = kMax[index];
    out_info->default_val = kDef[index];
    out_info->step_val = kStep[index];
    out_info->curve = SYNAPS_DSP_CURVE_LINEAR;
    out_info->flags = SYNAPS_DSP_PARAM_NONE;
    return SYNAPS_DSP_OK;
}

static synaps_dsp_status_t api_set_param(synaps_dsp_instance_t* inst, uint32_t index, float value) {
    if (!inst || index >= synaps_dsp_instance::PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->params[index] = synaps_dsp_instance::clamp_p(index, value);
    return SYNAPS_DSP_OK;
}

static float api_get_param(const synaps_dsp_instance_t* inst, uint32_t index) {
    if (!inst || index >= synaps_dsp_instance::PARAM_COUNT) return 0.0f;
    return inst->params[index];
}

static synaps_dsp_status_t api_process(synaps_dsp_instance_t* inst, const synaps_dsp_process_ctx_t* ctx) {
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    return inst->process(ctx);
}

static const synaps_dsp_api_t kApi = {
    SYNAPS_DSP_ABI_VERSION_MAJOR,
    SYNAPS_DSP_ABI_VERSION_MINOR,
    api_create,
    api_destroy,
    api_reset,
    api_set_sample_rate,
    api_get_io_spec,
    api_get_param_count,
    api_get_param_info,
    api_set_param,
    api_get_param,
    api_process
};

}  // namespace

extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void) {
    return &kApi;
}
