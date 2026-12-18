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
        PARAM_PITCH_ENV,
        PARAM_PITCH_DECAY,
        PARAM_TONE,
        PARAM_DRIVE,
        PARAM_CLICK,
        PARAM_LEVEL,
        PARAM_COUNT
    };

    std::array<float, PARAM_COUNT> params = {
        33.0f, 0.55f, 0.55f, 0.30f, 0.35f, 0.25f, 0.20f, 0.85f
    };

    float pitch_cv = 0.0f;
    float velocity = 0.85f;
    bool gate_high = false;

    double phase = 0.0;
    float amp_env = 0.0f;
    float pitch_env = 0.0f;
    float click_env = 0.0f;
    float declick_env = 1.0f;
    float smooth_drive = 0.25f;
    float smooth_gain = 0.85f;
    float lp_state = 0.0f;
    float dc_x_l = 0.0f;
    float dc_x_r = 0.0f;
    float dc_y_l = 0.0f;
    float dc_y_r = 0.0f;

    void retrigger(float vel) {
        velocity = std::clamp(vel, 0.05f, 1.0f);
        amp_env = 1.0f;
        pitch_env = 1.0f;
        click_env = 1.0f;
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
        velocity = 0.85f;
        phase = 0.0;
        amp_env = 0.0f;
        pitch_env = 0.0f;
        click_env = 0.0f;
        declick_env = 1.0f;
        smooth_drive = params[PARAM_DRIVE];
        smooth_gain = params[PARAM_LEVEL] * velocity;
        lp_state = 0.0f;
        dc_x_l = 0.0f;
        dc_x_r = 0.0f;
        dc_y_l = 0.0f;
        dc_y_r = 0.0f;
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
        const float mod_pitch = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][0] : 0.0f;
        const float mod_tone = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][0] : 0.0f;

        const float base_hz = midi_to_hz(params[PARAM_NOTE] + pitch_cv + mod_note);
        const float dec_norm = std::clamp(params[PARAM_DECAY] + mod_dec, 0.0f, 1.0f);
        const float p_env_amt = std::clamp(params[PARAM_PITCH_ENV] + mod_pitch, 0.0f, 1.0f);
        const float tone_norm = std::clamp(params[PARAM_TONE] + mod_tone, 0.0f, 1.0f);

        const float amp_tau_s = 0.06f + std::pow(dec_norm, 2.0f) * 1.40f;
        const float pitch_tau_s = 0.006f + std::pow(params[PARAM_PITCH_DECAY], 1.7f) * 0.12f;
        const float click_tau_s = 0.0015f + tone_norm * 0.008f;

        const float amp_decay_coeff = std::exp(-1.0f / (amp_tau_s * eff_sr));
        const float pitch_decay_coeff = std::exp(-1.0f / (pitch_tau_s * eff_sr));
        const float click_decay_coeff = std::exp(-1.0f / (click_tau_s * eff_sr));
        const float declick_coeff = 1.0f - std::exp(-1.0f / (0.002f * eff_sr));
        const float param_coeff = 1.0f - std::exp(-1.0f / (0.010f * eff_sr));

        const float sweep_octaves = p_env_amt * 3.5f;
        const float lp_alpha = std::clamp(0.04f + tone_norm * 0.55f, 0.01f, 0.90f);
        const float click_gain = params[PARAM_CLICK] * 0.65f;
        const float gain = params[PARAM_LEVEL] * velocity;

        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            const float inst_hz = base_hz * std::pow(2.0f, pitch_env * sweep_octaves);
            phase += static_cast<double>(inst_hz) / static_cast<double>(eff_sr);
            if (phase >= 1.0) phase -= std::floor(phase);

            const float body = std::sin(static_cast<float>(phase) * kTwoPi) * amp_env;
            const float noise = rng.next_unit();
            lp_state += lp_alpha * (noise - lp_state);
            const float transient = lp_state * click_env * click_gain;

            declick_env += declick_coeff * (1.0f - declick_env);
            smooth_drive += param_coeff * (params[PARAM_DRIVE] - smooth_drive);
            smooth_gain += param_coeff * (gain - smooth_gain);
            // synaps_dc_blocker_v1
            const float dc_a = 1.0f - (kTwoPi * 18.0f / eff_sr);
            const float sat_x = soft_sat((body + transient) * declick_env, smooth_drive);
            const float dc_y = sat_x - dc_x_l + dc_a * dc_y_l;
            dc_x_l = sat_x;
            dc_y_l = dc_y;
            write_mono_to_outputs(dc_y, smooth_gain, out_l, out_r, i);

            amp_env *= amp_decay_coeff;
            pitch_env *= pitch_decay_coeff;
            click_env *= click_decay_coeff;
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
        "note", "decay", "pitch_env", "pitch_decay", "tone", "drive", "click", "level"
    };
    static const char* const kUnits[synaps_dsp_instance::PARAM_COUNT] = {
        "midi", "", "", "", "", "", "", ""
    };
    static const float kMin[synaps_dsp_instance::PARAM_COUNT] = {0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f};
    static const float kMax[synaps_dsp_instance::PARAM_COUNT] = {127.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.5f};
    static const float kDef[synaps_dsp_instance::PARAM_COUNT] = {33.0f, 0.55f, 0.55f, 0.30f, 0.35f, 0.25f, 0.20f, 0.85f};
    static const float kStep[synaps_dsp_instance::PARAM_COUNT] = {1.0f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f, 0.01f};

    std::memset(out_info, 0, sizeof(*out_info));
    out_info->index = index;
    std::snprintf(out_info->id, sizeof(out_info->id), "%s", kIds[index]);
    std::snprintf(out_info->name, sizeof(out_info->name), "%s", kIds[index]);
    std::snprintf(out_info->unit, sizeof(out_info->unit), "%s", kUnits[index]);
    std::snprintf(out_info->group, sizeof(out_info->group), "%s", "deep_kick");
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
