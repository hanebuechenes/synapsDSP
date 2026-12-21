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
    double hp_z1 = 0.0, hp_z2 = 0.0;
    double lp_z1 = 0.0, lp_z2 = 0.0;
    double bp_z1 = 0.0, bp_z2 = 0.0;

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
        declick_env = 1.0f;
        lp_state = 0.0f;
        hp_lp_state = 0.0f;
        out_lp_state = 0.0f;
        hp_z1 = hp_z2 = lp_z1 = lp_z2 = bp_z1 = bp_z2 = 0.0;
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

        if (!ctx || !ctx->audio_out || ctx->num_frames == 0) {
            return SYNAPS_DSP_ERR_INVALID_ARG;
        }
        float* out_l = ctx->audio_out[0];
        float* out_r = ctx->audio_out[1];
        if (!out_l) return SYNAPS_DSP_ERR_INVALID_ARG;

        const float eff_sr = (ctx->sample_rate > 0.0) ? static_cast<float>(ctx->sample_rate) : sr;
        handle_events(ctx);

        constexpr float kPi = 3.14159265358979323846f;
        const float mod_note  = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][0] * 12.0f : 0.0f;
        const float mod_dec   = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][0] : 0.0f;
        const float mod_hpf   = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][0] : 0.0f;
        const float mod_metal = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][0] : 0.0f;

        const float base_hz   = std::clamp(midi_to_hz(params[PARAM_NOTE] + pitch_cv + mod_note), 320.0f, 4200.0f);
        const float dec_norm  = std::clamp(params[PARAM_DECAY] + mod_dec, 0.0f, 1.0f);
        const float hpf_norm  = std::clamp(params[PARAM_HPF] + mod_hpf, 0.0f, 1.0f);
        const float metal_amt = std::clamp(params[PARAM_METAL] + mod_metal, 0.0f, 1.0f);
        const float noise_amt = std::clamp(params[PARAM_NOISE], 0.0f, 1.0f);
        const float lpf_norm  = std::clamp(params[PARAM_LPF], 0.0f, 1.0f);
        const float spread    = 1.0f + std::clamp(params[PARAM_INHARM], 0.0f, 1.0f) * 0.25f;
        const float gain      = std::clamp(params[PARAM_LEVEL], 0.0f, 1.5f) * velocity * 1.15f;

        const float dec_s  = 0.015f + std::pow(dec_norm, 1.65f) * 0.40f;
        const float k_env  = std::exp(-1.0f / (dec_s * eff_sr));
        const float k_snap = std::exp(-1.0f / (0.0020f * eff_sr));

        const float hp_hz = std::clamp(2400.0f * std::pow(2.0f, hpf_norm * 2.2f), 1800.0f, eff_sr * 0.40f);
        const float lp_hz = std::clamp(2800.0f * std::pow(2.0f, lpf_norm * 2.3f), 2600.0f, eff_sr * 0.46f);
        const float g_hp  = std::tan(kPi * hp_hz / eff_sr);
        const float g_lp  = std::tan(kPi * lp_hz / eff_sr);

        static constexpr float kRatios[6] = {1.0f, 1.342f, 1.618f, 1.912f, 2.387f, 2.915f};
        const double k_declick = 1.0 - std::exp(-1.0 / (0.0025 * eff_sr));

        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            double metal = 0.0;
            for (int m = 0; m < 6; ++m) {
                const double ratio = static_cast<double>(kRatios[m]) * (1.0 + (m - 2.5) * 0.04 * (spread - 1.0));
                const double f = static_cast<double>(base_hz) * ratio;
                phases[m] += f / static_cast<double>(eff_sr);
                if (phases[m] >= 1.0) phases[m] -= std::floor(phases[m]);
                const double ph_m = kTwoPi * phases[m] * (1.0 + 0.05 * m);
                const double sq = 0.72 * std::sin(ph_m) + 0.28 * std::sin(2.0 * ph_m + 0.4 * m);
                metal += sq * (0.20 / (1.0 + 0.14 * m));
            }
            const double noise = static_cast<double>(rng.next_unit()) * 2.0 - 1.0;
            declick_env += (1.0f - declick_env) * static_cast<float>(k_declick);
            const double env_d = static_cast<double>(env) * static_cast<double>(declick_env);
            double snap_d = (env > 0.0f) ? std::pow(static_cast<double>(env), 14.0) : 0.0;
            double sig = (metal * (0.20 + 0.80 * metal_amt) + noise * (0.20 + 0.80 * noise_amt)) * env_d;
            sig += noise * snap_d * 0.06;

            const double a1_hp = 1.0 / (1.0 + g_hp * (g_hp + 0.50));
            const double v3_hp = sig - hp_z2;
            const double v1_hp = a1_hp * hp_z1 + g_hp * a1_hp * v3_hp;
            const double v2_hp = hp_z2 + g_hp * v1_hp;
            hp_z1 = 2.0 * v1_hp - hp_z1;
            hp_z2 = 2.0 * v2_hp - hp_z2;
            const double hp = sig - 0.50 * v1_hp - v2_hp;

            const double a1_lp = 1.0 / (1.0 + g_lp * (g_lp + 0.45));
            const double v3_lp = hp - lp_z2;
            const double v1_lp = a1_lp * lp_z1 + g_lp * a1_lp * v3_lp;
            const double v2_lp = lp_z2 + g_lp * v1_lp;
            lp_z1 = 2.0 * v1_lp - lp_z1;
            lp_z2 = 2.0 * v2_lp - lp_z2;

            const double sat = std::tanh(v2_lp * 1.45) / std::tanh(1.45);
            const float sample = synaps_deep_drums::soft_sat(static_cast<float>(sat * gain), 0.12f) * 0.88f;

            const float side = static_cast<float>((lp_z1 - lp_z2) * 0.14 * 0.35f);
            out_l[i] = std::clamp(sample + side, -1.0f, 1.0f);
            if (out_r) out_r[i] = std::clamp(sample - side, -1.0f, 1.0f);

            env = static_cast<float>(env_d * k_env);
            snap_d *= k_snap;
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
