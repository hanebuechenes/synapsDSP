#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

namespace synaps::dsp::wurmloch {

struct Params {
    float core_mix = 0.65f;
    float pitch_semi = 0.0f;
    float paraphony_spread = 0.45f;
    uint8_t topology_id = 3;
    float topo_morph = 0.35f;
    float feedback_amt = 0.45f;
    uint8_t trig_mode = 0;
    uint32_t seed_base = 0x57524D31u;
    float drift_amt = 0.35f;
    float plock_depth = 0.60f;
    float phase_smear = 0.55f;
    float ms_width = 1.45f;
    float sub_mono_hz = 110.0f;
    float gain = 0.92f;
};

class WurmlochModule {
public:
    void prepare(double sample_rate, uint32_t max_block) noexcept;
    void set_params(const Params& params) noexcept;
    void reset() noexcept;
    void trigger(bool rising, float vel, uint32_t seed) noexcept;
    void process_block(float* out_l, float* out_r, size_t num_frames) noexcept;

private:
    struct ChorusDelay {
        std::array<float, 2048> buf{};
        size_t idx = 0;
        float phase = 0.f;
        float process(float x, float rate_hz, float depth_samples, float sr) noexcept;
    };

    static float poly_blep(float t, float dt) noexcept;
    static float fast_tanh(float x) noexcept;
    float render_osc_saw_pwm(float& phase, float freq, float pwm, float mix_pwm) noexcept;

    double sr_ = 48000.0;
    uint32_t max_block_ = 1024;
    Params params_{};

    // Oszillator-Phasen (Unison + Sub)
    float ph_saw1_ = 0.f;
    float ph_saw2_ = 0.27f;
    float ph_pls1_ = 0.51f;
    float ph_pls2_ = 0.79f;
    float ph_sub_  = 0.f;
    float ph_lfo_  = 0.f;

    // 4-Pol SVF (2x2-Pol kaskadiert) L/R
    float lp1_l_ = 0.f, bp1_l_ = 0.f, lp2_l_ = 0.f, bp2_l_ = 0.f;
    float lp1_r_ = 0.f, bp1_r_ = 0.f, lp2_r_ = 0.f, bp2_r_ = 0.f;

    // Feedback & DC-Blocker
    float fb_l_ = 0.f, fb_r_ = 0.f;
    float dc_x1_l_ = 0.f, dc_y1_l_ = 0.f;
    float dc_x1_r_ = 0.f, dc_y1_r_ = 0.f;

    // Hüllkurven (Amp + Filter)
    bool gate_on_ = false;
    float vel_ = 1.f;
    float amp_env_ = 0.f;
    float flt_env_ = 0.f;
    uint32_t trig_counter_ = 0;
    uint32_t rng_ = 0x57524D31u;

    // Stereo Virus-Chorus
    ChorusDelay cho_l_{};
    ChorusDelay cho_r_{};
};

} // namespace synaps::dsp::wurmloch
