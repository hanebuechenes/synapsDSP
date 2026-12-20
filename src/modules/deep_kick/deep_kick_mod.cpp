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

    double sub_phase = 0.0;
    double harm_phase = 0.0;
    float punch_env = 0.0f;
    float sub_env = 0.0f;
    float svf_ic1 = 0.0f;
    float svf_ic2 = 0.0f;
    float bp_z1 = 0.0f;
    float bp_z2 = 0.0f;

    void retrigger(float vel) {
        velocity = std::clamp(vel, 0.05f, 1.0f);
        amp_env = 1.0f;
        pitch_env = 1.0f;
        punch_env = 1.0f;
        sub_env = 1.0f;
        click_env = 1.0f;
        declick_env = 0.05f;
        phase = 0.0;
        sub_phase = 0.0;
        harm_phase = 0.0;
        svf_ic1 = 0.0f;
        svf_ic2 = 0.0f;
        bp_z1 = 0.0f;
        bp_z2 = 0.0f;
    }

    static float clamp_p(uint32_t idx, float v) {
        if (!std::isfinite(v)) return 0.0f;
        if (idx == PARAM_NOTE) return std::clamp(v, 0.0f, 127.0f);
        if (idx == PARAM_LEVEL) return std::clamp(v, 0.0f, 1.5f);
        return std::clamp(v, 0.0f, 1.0f);
    }

    void reset_state(uint64_t seed) {
        params = {
            33.0f, 0.55f, 0.55f, 0.30f, 0.35f, 0.25f, 0.20f, 0.85f
        };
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
        sub_phase = 0.0;
        harm_phase = 0.0;
        punch_env = 0.0f;
        sub_env = 0.0f;
        svf_ic1 = 0.0f;
        svf_ic2 = 0.0f;
        bp_z1 = 0.0f;
        bp_z2 = 0.0f;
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
        constexpr float kPi = 3.14159265358979323846f;
        using synaps_deep_drums::kTwoPi;
        using synaps_deep_drums::midi_to_hz;
        using synaps_deep_drums::write_mono_to_outputs;

        if (!ctx || !ctx->audio_out || ctx->num_frames == 0) {
            return SYNAPS_DSP_ERR_INVALID_ARG;
        }
        float* out_l = ctx->audio_out[0];
        float* out_r = ctx->audio_out[1];
        if (!out_l) return SYNAPS_DSP_ERR_INVALID_ARG;

        const float eff_sr = (ctx->sample_rate > 0.0) ? static_cast<float>(ctx->sample_rate) : sr;
        handle_events(ctx);

        const float mod_note  = (ctx->mod_in && ctx->mod_in[0]) ? ctx->mod_in[0][0] * 12.0f : 0.0f;
        const float mod_dec   = (ctx->mod_in && ctx->mod_in[1]) ? ctx->mod_in[1][0] : 0.0f;
        const float mod_pitch = (ctx->mod_in && ctx->mod_in[2]) ? ctx->mod_in[2][0] : 0.0f;
        const float mod_tone  = (ctx->mod_in && ctx->mod_in[3]) ? ctx->mod_in[3][0] : 0.0f;

        const float base_hz   = std::clamp(midi_to_hz(params[PARAM_NOTE] + pitch_cv + mod_note), 24.0f, 140.0f);
        const float dec_norm  = std::clamp(params[PARAM_DECAY] + mod_dec, 0.0f, 1.0f);
        const float p_env_amt = std::clamp(params[PARAM_PITCH_ENV] + mod_pitch, 0.0f, 1.0f);
        const float tone_norm = std::clamp(params[PARAM_TONE] + mod_tone, 0.0f, 1.0f);
        const float drv_param = std::clamp(params[PARAM_DRIVE], 0.0f, 1.0f);
        const float clk_param = std::clamp(params[PARAM_CLICK], 0.0f, 1.0f);
        const float lvl_param = std::clamp(params[PARAM_LEVEL], 0.0f, 1.5f);

        const float os_sr = eff_sr * 2.0f;
        const float amp_tau_s   = 0.09f + std::pow(dec_norm, 1.8f) * 0.65f;
        const float sub_tau_s   = 0.16f + std::pow(dec_norm, 1.6f) * 1.05f;
        const float pitch_tau_s = 0.012f + std::pow(params[PARAM_PITCH_DECAY], 1.5f) * 0.065f;
        const float punch_tau_s = 0.014f + tone_norm * 0.026f;
        const float click_tau_s = 0.0022f + tone_norm * 0.0032f;

        const float k_amp   = std::exp(-1.0f / (amp_tau_s   * os_sr));
        const float k_sub   = std::exp(-1.0f / (sub_tau_s   * os_sr));
        const float k_pitch = std::exp(-1.0f / (pitch_tau_s * os_sr));
        const float k_punch = std::exp(-1.0f / (punch_tau_s * os_sr));
        const float k_click = std::exp(-1.0f / (click_tau_s * os_sr));

        const float declick_coeff = 1.0f - std::exp(-1.0f / (0.002f * eff_sr));
        const float param_coeff   = 1.0f - std::exp(-1.0f / (0.010f * eff_sr));
        const float sweep_octaves = 1.2f + p_env_amt * 3.2f;

        const float cutoff_hz = std::clamp(220.0f + tone_norm * 3600.0f, 180.0f, os_sr * 0.40f);
        const float g_svf = std::tan(static_cast<float>(kPi) * cutoff_hz / os_sr);
        const float k_res = 0.32f + (1.0f - tone_norm) * 0.28f;
        const float a1 = 1.0f / (1.0f + g_svf * (g_svf + k_res));
        const float a2 = g_svf * a1;

        const float dc_r = 1.0f - (static_cast<float>(kTwoPi) * 10.0f / eff_sr);

        for (uint32_t i = 0; i < ctx->num_frames; ++i) {
            smooth_drive += param_coeff * (drv_param - smooth_drive);
            smooth_gain  += param_coeff * (lvl_param * velocity - smooth_gain);
            declick_env  += declick_coeff * (1.0f - declick_env);

            float accum = 0.0f;
            for (int os = 0; os < 2; ++os) {
                const float p_curve = pitch_env * pitch_env * pitch_env;
                const double f_body = static_cast<double>(base_hz * std::pow(2.0f, sweep_octaves * p_curve));
                const double f_sub  = std::max(24.0, static_cast<double>(base_hz) * 0.5);

                phase += f_body / static_cast<double>(os_sr);
                if (phase >= 1.0) phase -= std::floor(phase);

                sub_phase += f_sub / static_cast<double>(os_sr);
                if (sub_phase >= 1.0) sub_phase -= std::floor(sub_phase);

                harm_phase += (f_body * 2.0) / static_cast<double>(os_sr);
                if (harm_phase >= 1.0) harm_phase -= std::floor(harm_phase);

                const float body_osc = static_cast<float>(std::sin(kTwoPi * phase)) * (0.55f + 0.65f * punch_env);
                const float sub_osc  = static_cast<float>(std::sin(kTwoPi * sub_phase)) * (0.45f + 0.45f * tone_norm);
                const float harm_osc = static_cast<float>(std::sin(kTwoPi * harm_phase)) * (0.12f * smooth_drive * punch_env);

                const float noise = (rng.next_unit() * 2.0f - 1.0f);
                const float f_bp = std::clamp(2.0f * std::sin(static_cast<float>(kPi) * (1500.0f + tone_norm * 2800.0f) / os_sr), 0.02f, 0.80f);
                bp_z1 += f_bp * (noise - bp_z1 - 0.68f * bp_z2);
                bp_z2 += f_bp * bp_z1;
                const float click_sig = bp_z2 * click_env * clk_param * 1.15f;

                float mix = (body_osc * amp_env * amp_env) + (sub_osc * sub_env * 0.68f) + (harm_osc * amp_env) + click_sig;

                const float drv = 1.0f + smooth_drive * 3.8f;
                const float y = mix * drv;
                const float sat = (y >= 0.0f)
                    ? std::tanh(y + 0.12f * smooth_drive * y * y)
                    : std::tanh(y * (1.0f - 0.08f * smooth_drive));
                const float norm = std::tanh(drv + 0.12f * smooth_drive * drv * drv);
                mix = (norm > 1e-6f) ? (sat / norm) : sat;

                const float v3 = mix - svf_ic2;
                const float v1 = a1 * svf_ic1 + a2 * v3;
                const float v2 = svf_ic2 + g_svf * v1;
                svf_ic1 = 2.0f * v1 - svf_ic1;
                svf_ic2 = 2.0f * v2 - svf_ic2;

                accum += v2;

                amp_env   *= k_amp;
                sub_env   *= k_sub;
                pitch_env *= k_pitch;
                punch_env *= k_punch;
                click_env *= k_click;
            }

            float sample = (accum * 0.5f) * smooth_gain * declick_env;

            const float y_dc = sample - dc_x_l + dc_r * dc_y_l;
            dc_x_l = sample;
            dc_y_l = y_dc;
            sample = std::clamp(y_dc, -1.0f, 1.0f);

            out_l[i] = sample;
            if (out_r) out_r[i] = sample;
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
