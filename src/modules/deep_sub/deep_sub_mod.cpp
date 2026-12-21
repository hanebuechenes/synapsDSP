#include "../deep_drums/deep_drum_common.h"

#include <array>
#include <cstdio>
#include <new>

struct synaps_dsp_instance {
    float sr = 48000.0f;
    uint32_t max_block = 4096;

    enum ParamId {
        PARAM_NOTE = 0,
        PARAM_DECAY,
        PARAM_WARMTH,
        PARAM_CUTOFF,
        PARAM_GLIDE,
        PARAM_DRIVE,
        PARAM_SUB_BOOST,
        PARAM_LEVEL,
        PARAM_COUNT
    };

    std::array<float, PARAM_COUNT> params = {
        33.0f, 0.70f, 0.25f, 0.35f, 0.15f, 0.20f, 0.60f, 0.85f
    };

    float pitch_cv = 0.0f;
    float velocity = 0.85f;
    bool gate_high = false;

    double phase = 0.0;
    float current_hz = 55.0f;
    float env = 0.0f;
    float lp1 = 0.0f;
    float lp2 = 0.0f;
    float dc_x = 0.0f;
    float dc_y = 0.0f;

    void trigger_on(float vel) {
        velocity = std::clamp(vel, 0.05f, 1.0f);
        gate_high = true;
        env = 1.0f;
    }

    void trigger_off() {
        gate_high = false;
    }

    static float clamp_p(uint32_t idx, float v) {
        if (!std::isfinite(v)) return 0.0f;
        if (idx == PARAM_NOTE) return std::clamp(v, 0.0f, 127.0f);
        if (idx == PARAM_LEVEL) return std::clamp(v, 0.0f, 1.5f);
        return std::clamp(v, 0.0f, 1.0f);
    }

    void reset_state() {
        phase = 0.0;
        env = 0.0f;
        lp1 = 0.0f;
        lp2 = 0.0f;
        dc_x = 0.0f;
        dc_y = 0.0f;
        pitch_cv = 0.0f;
        gate_high = false;
        current_hz = synaps_deep_drums::midi_to_hz(params[PARAM_NOTE]);
    }

    void handle_events(const synaps_dsp_process_ctx_t* ctx) {
        if (!ctx || !ctx->events || ctx->num_events == 0) return;
        for (uint32_t i = 0; i < ctx->num_events; ++i) {
            const auto& ev = ctx->events[i];
            switch (ev.type) {
                case SYNAPS_DSP_EVENT_NOTE_ON:
                    if (ev.data2 > 0) {
                        params[PARAM_NOTE] = std::clamp(static_cast<float>(ev.data1), 0.0f, 127.0f);
                        trigger_on(static_cast<float>(ev.data2) / 127.0f);
                    } else {
                        trigger_off();
                    }
                    break;
                case SYNAPS_DSP_EVENT_NOTE_OFF:
                    trigger_off();
                    break;
                case SYNAPS_DSP_EVENT_GATE: {
                    const bool high = (ev.value > 0.5f) || (ev.data2 > 0);
                    if (high) {
                        trigger_on((ev.value > 0.0f) ? ev.value : 0.85f);
                    } else {
                        trigger_off();
                    }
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
        const float mod_warm = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][0] : 0.0f;
        const float mod_cut = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][0] : 0.0f;
        const float mod_dec = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][0] : 0.0f;

        const float target_hz = midi_to_hz(params[PARAM_NOTE] + pitch_cv + mod_note);
        const float warmth = std::clamp(params[PARAM_WARMTH] + mod_warm, 0.0f, 1.0f);
        const float cutoff = std::clamp(params[PARAM_CUTOFF] + mod_cut, 0.0f, 1.0f);
        const float dec_norm = std::clamp(params[PARAM_DECAY] + mod_dec, 0.0f, 1.0f);

        const float glide_s = 0.002f + std::pow(params[PARAM_GLIDE], 2.0f) * 0.25f;
        const float glide_coeff = std::exp(-1.0f / (glide_s * eff_sr));

        const float rel_s = gate_high
            ? (0.20f + std::pow(dec_norm, 2.0f) * 2.50f)
            : (0.04f + std::pow(dec_norm, 1.8f) * 1.20f);
        const float env_coeff = std::exp(-1.0f / (rel_s * eff_sr));

        // synaps_dc_blocker_v1
        const float cut_hz = 60.0f * std::pow(2.0f, cutoff * 5.0f);
        const float lp_alpha = std::clamp(1.0f - std::exp(-kTwoPi * cut_hz / eff_sr), 0.002f, 0.85f);
        const float dc_r = std::exp(-kTwoPi * 40.0f / eff_sr);
        const float gain = params[PARAM_LEVEL] * velocity * (0.85f + params[PARAM_SUB_BOOST] * 0.35f);

        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            current_hz = target_hz + (current_hz - target_hz) * glide_coeff;
            phase += static_cast<double>(current_hz) / static_cast<double>(eff_sr);
            if (phase >= 1.0) phase -= std::floor(phase);

            const float p = static_cast<float>(phase);
            const float sine = std::sin(p * kTwoPi);
            const float tri = 1.0f - 4.0f * std::abs(std::round(p - 0.25f) - (p - 0.25f));
            const float osc = sine * (1.0f - warmth * 0.65f) + tri * (warmth * 0.65f);

            lp1 += lp_alpha * (osc - lp1);
            lp2 += lp_alpha * (lp1 - lp2);

            const float shaped = soft_sat(lp2 * env, params[PARAM_DRIVE]);
            const float dc_out = shaped - dc_x + dc_r * dc_y;
            dc_x = shaped;
            dc_y = dc_out;
            write_mono_to_outputs(dc_out, gain, out_l, out_r, i);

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
    d->reset_state();
    *out_inst = d;
    return SYNAPS_DSP_OK;
}

static void api_destroy(synaps_dsp_instance_t* inst) {
    delete inst;
}

static synaps_dsp_status_t api_reset(synaps_dsp_instance_t* inst, uint64_t seed) {
    (void)seed;
    if (!inst) return SYNAPS_DSP_ERR_INVALID_ARG;
    inst->reset_state();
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
        "note", "decay", "warmth", "cutoff", "glide", "drive", "sub_boost", "level"
    };
    static const char* const kUnits[synaps_dsp_instance::PARAM_COUNT] = {
        "midi", "", "", "", "", "", "", ""
    };
    static const float kMin[synaps_dsp_instance::PARAM_COUNT] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    static const float kMax[synaps_dsp_instance::PARAM_COUNT] = {127.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.5f};
    static const float kDef[synaps_dsp_instance::PARAM_COUNT] = {33.0f, 0.70f, 0.25f, 0.35f, 0.15f, 0.20f, 0.60f, 0.85f};
    static const float kStep[synaps_dsp_instance::PARAM_COUNT] = {1.0f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f};

    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    std::snprintf(out_info->id, sizeof(out_info->id), "%s", kIds[index]);
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", kIds[index]);
    std::snprintf(out_info->unit, sizeof(out_info->unit), "%s", kUnits[index]);
    std::snprintf(out_info->group, sizeof(out_info->group), "%s", "deep_sub");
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
