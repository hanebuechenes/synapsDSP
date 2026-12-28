#include "wurmloch.hpp"
#include <algorithm>
#include <cmath>
namespace synaps::dsp::wurmloch {
namespace {
constexpr double k2Pi = 6.28318530717958647692, kPi = 3.14159265358979323846;
inline float ftanh(float x) noexcept {
    x = std::clamp(x, -8.f, 8.f);
    const float x2 = x * x;
    return x * (27.f + x2) / (27.f + 9.f * x2);
}
}
float Allpass1::process(float x, float c) noexcept {
    c = std::clamp(c, -0.92f, 0.92f);
    const float y = c * x + z1;
    z1 = x - c * y;
    return y;
}
float DcBlocker::process(float x, float r) noexcept {
    const float y = x - x1 + r * y1;
    x1 = x; y1 = y;
    return y;
}
uint32_t WurmlochModule::xorshift32(uint32_t& s) noexcept {
    uint32_t x = s ? s : 0x9E3779B9u;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return s = x;
}
float WurmlochModule::hash_unit(uint32_t h) noexcept {
    return (static_cast<float>(h & 0x00FFFFFFu) / 8388607.5f) - 1.0f;
}
float WurmlochModule::soft_clip(float x) noexcept { return ftanh(x); }

void WurmlochModule::prepare(double sr, size_t) noexcept {
    sr_ = (sr > 1000.0) ? sr : 48000.0;
    reset();
}
void WurmlochModule::reset() noexcept {
    rng_ = params_.seed_base ? params_.seed_base : 0x57524D31u;
    trig_cnt_ = 0; cursor_ = 0; env_ = 0; vel_ = 1; slip_ = 0;
    ph_.fill(0); fm_ph_.fill(0);
    lx_ = 0.1; ly_ = lz_ = 0; fbl_ = fbr_ = 0;
    for (auto& a : apl_) a.reset();
    for (auto& a : apr_) a.reset();
    subl_ = subr_ = 0; dcl_.reset(); dcr_.reset();
    uint32_t s = rng_;
    for (auto& sl : ring_) {
        sl.pitch_semi = hash_unit(xorshift32(s)) * 5.f;
        sl.fm_index   = 0.5f * (hash_unit(xorshift32(s)) + 1.f);
        sl.smear      = 0.5f * (hash_unit(xorshift32(s)) + 1.f);
        sl.topo_bias  = hash_unit(xorshift32(s));
    }
}
void WurmlochModule::advance_trigger(float vel, uint32_t seed) noexcept {
    ++trig_cnt_; vel_ = std::clamp(vel, 0.f, 1.f);
    env_ = std::max(env_, 0.45f + 0.55f * vel_);
    rng_ ^= (params_.seed_base ^ seed ^ (trig_cnt_ * 0x27D4EB2Du));
    const uint32_t h1 = xorshift32(rng_), h2 = xorshift32(rng_);
    cursor_ = (cursor_ + 1) % kPlockSlots;
    const float d = std::clamp(params_.drift_amt, 0.f, 1.f);
    if (d > 0.001f) {
        auto& sl = ring_[cursor_];
        sl.pitch_semi = std::clamp(sl.pitch_semi + hash_unit(h1) * 7.f * d, -24.f, 24.f);
        sl.fm_index   = std::clamp(sl.fm_index + hash_unit(h2) * 0.4f * d, 0.f, 1.f);
        sl.smear      = std::clamp(sl.smear + hash_unit(h1 ^ h2) * 0.35f * d, 0.f, 1.f);
    }
    slip_ = std::fmod(slip_ + hash_unit(h2) * static_cast<float>(kPi) * (0.25f + d), static_cast<float>(k2Pi));
}
void WurmlochModule::trigger(bool on, float vel, uint32_t seed) noexcept {
    if (on) advance_trigger(vel, seed);
    else env_ *= 0.25f;
}
void WurmlochModule::render_core(float freq, float fm, float chaos, float& l, float& r) noexcept {
    const double dt = 1.0 / sr_;
    lx_ = std::clamp(lx_ + 10.0 * (ly_ - lx_) * dt * 0.08, -25.0, 25.0);
    ly_ = std::clamp(ly_ + (lx_ * (28.0 - lz_) - ly_) * dt * 0.08, -25.0, 25.0);
    lz_ = std::clamp(lz_ + (lx_ * ly_ - (8.0 / 3.0) * lz_) * dt * 0.08, 0.0, 50.0);
    const float ch = static_cast<float>(std::tanh(lx_ * 0.18)) * chaos;
    const float sp = std::clamp(params_.paraphony_spread, 0.f, 1.f);
    float sl = 0.f, sr = 0.f;
    for (size_t v = 0; v < kNumVoices; ++v) {
        const float idx = static_cast<float>(v) - 1.5f;
        const float ratio_l = (sp < 0.001f) ? 1.f : std::pow(2.f, idx * sp * 0.085f);
        const float ratio_r = (sp < 0.001f) ? 1.f : std::pow(2.f, -idx * sp * 0.095f);
        ph_[v] += (freq * ratio_l) / sr_;
        if (ph_[v] >= 1.0) ph_[v] -= 1.0;
        fm_ph_[v] += (freq * ratio_r * (2.5 + 0.5 * static_cast<double>(v))) / sr_;
        if (fm_ph_[v] >= 1.0) fm_ph_[v] -= 1.0;

        const double ph_r = std::fmod(ph_[v] + 0.125 * (static_cast<double>(v) + 1.0) + slip_ / k2Pi, 1.0);
        const float mod_l = static_cast<float>(std::sin(k2Pi * fm_ph_[v])) * fm * 2.2f + ch * 0.65f;
        const float mod_r = static_cast<float>(std::cos(k2Pi * fm_ph_[v] * 1.17)) * fm * 2.4f - ch * 0.65f;

        const float wt_l = static_cast<float>(std::sin(k2Pi * ph_[v] + mod_l));
        const float wt_r = static_cast<float>(std::sin(k2Pi * (ph_r < 0 ? ph_r + 1.0 : ph_r) + mod_r));

        // Durchsetzungsfähige FM-Faltung + Spulen-Oberton-Kante
        const float tz_l = ftanh(wt_l * (1.4f + fm * 3.1f) + ch * 0.9f);
        const float tz_r = ftanh(wt_r * (1.4f + fm * 3.3f) - ch * 0.9f);
        const float sig_l = (1.f - params_.core_mix) * wt_l + params_.core_mix * tz_l;
        const float sig_r = (1.f - params_.core_mix) * wt_r + params_.core_mix * tz_r;

        const float pan = 0.5f + idx * 0.34f * std::max(sp, 0.35f);
        sl += sig_l * (1.f - pan) + sig_r * (pan * 0.25f);
        sr += sig_r * pan + sig_l * ((1.f - pan) * 0.25f);
    }
    l = sl / 4.f;
    r = sr / 4.f;
}
void WurmlochModule::apply_topology(float& l, float& r, float sub) noexcept {
    const float fb = std::clamp(params_.feedback_amt, 0.f, 0.85f);
    const float m  = std::clamp(params_.topo_morph, 0.f, 1.f);
    l = ftanh(l + fbl_ * fb * 0.45f);
    r = ftanh(r - fbr_ * fb * 0.45f);
    switch (static_cast<Topology>(params_.topology_id % 6)) {
        case Topology::ParallelKern:
            l = 0.72f * l + 0.28f * sub; r = 0.72f * r - 0.28f * sub; break;
        case Topology::KreuzFmSchleife: {
            const float xl = ftanh(l + r * 0.55f * fb);
            const float xr = ftanh(r - l * 0.55f * fb);
            l = xl; r = xr; break;
        }
        case Topology::SpulenResonator:
            l = 0.45f * l + 0.55f * apl_[0].process(l, 0.78f);
            r = 0.45f * r + 0.55f * apr_[0].process(r, -0.78f); break;
        case Topology::WurmlochBruecke: {
            const float mid = 0.5f * (l + r);
            const float side = 0.5f * (l - r) * (1.f + 0.8f * m);
            l = mid + side; r = mid - side; break;
        }
        case Topology::SchwarmParaphon:
            l = 0.78f * l + 0.22f * sub; r = 0.78f * r - 0.22f * sub; break;
        default: break;
    }
    fbl_ = l; fbr_ = r;
}
void WurmlochModule::apply_smear(float& l, float& r, float amt) noexcept {
    amt = std::clamp(amt, 0.f, 1.f);
    if (amt <= 1e-4f) return;
    const float c = 0.25f + 0.62f * amt;
    float sl = l, sr = r;
    for (size_t i = 0; i < kAllpassStages; ++i) {
        const float sc = (i % 2 == 0) ? c : -c * 0.75f;
        sl = apl_[i].process(sl, sc);
        sr = apr_[i].process(sr, -sc);
    }
    l = (1.f - amt) * l + amt * sl;
    r = (1.f - amt) * r + amt * sr;
}
void WurmlochModule::apply_ms_sub(float& l, float& r) noexcept {
    const float a = 1.f - std::exp(-static_cast<float>(k2Pi) * std::clamp(params_.sub_mono_hz, 40.f, 250.f) / static_cast<float>(sr_));
    subl_ += a * (l - subl_);
    subr_ += a * (r - subr_);
    const float sub = 0.5f * (subl_ + subr_);
    const float hl = l - subl_, hr = r - subr_;
    const float mid = 0.5f * (hl + hr);
    const float side = 0.5f * (hl - hr) * std::clamp(params_.ms_width, 0.f, 2.f);
    // Psy-Tech High-Shelf / Spulen-Exciter auf den oberen Bändern
    const float exc_l = hl - apl_[kAllpassStages - 1].process(hl, 0.55f);
    const float exc_r = hr - apr_[kAllpassStages - 1].process(hr, -0.55f);
    l = sub * 1.45f + (mid + side) * 1.15f + exc_l * 0.25f;
    r = sub * 1.45f + (mid - side) * 1.15f + exc_r * 0.25f;
}
void WurmlochModule::process_block(float* l, float* r, size_t n) noexcept {
    if (!l || !r || !n) return;
    const auto& sl = ring_[cursor_];
    const float pd = std::clamp(params_.plock_depth, 0.f, 1.f);
    const auto mode = static_cast<TrigMode>(params_.trig_mode % 3);
    const float sp = (mode == TrigMode::SeqRing) ? sl.pitch_semi : (mode == TrigMode::HybridBlend ? sl.pitch_semi * pd : 0.f);
    const float sf = (mode == TrigMode::SeqRing) ? sl.fm_index   : (mode == TrigMode::HybridBlend ? sl.fm_index * pd   : 0.f);
    const float ss = (mode == TrigMode::SeqRing) ? sl.smear      : (mode == TrigMode::HybridBlend ? sl.smear * pd      : 0.f);
    const float freq  = 440.f * std::pow(2.f, (params_.pitch_semi + sp - 69.f) / 12.f);
    const float fm    = std::clamp(0.45f + sf * 1.1f, 0.f, 1.8f);
    const float sm    = std::clamp(params_.phase_smear + ss * 0.5f, 0.f, 1.f);
    const float ch    = std::clamp(0.25f + params_.drift_amt * 0.75f, 0.f, 1.f);
    const float dec   = std::exp(-1.f / (0.24f * static_cast<float>(sr_)));
    for (size_t i = 0; i < n; ++i) {
        float ol = 0.f, or_ = 0.f;
        render_core(freq, fm, ch, ol, or_);
        apply_topology(ol, or_, 0.5f * (ol + or_));
        apply_smear(ol, or_, sm);
        apply_ms_sub(ol, or_);
        env_ *= dec;
        const float g = params_.gain * (0.55f + 0.45f * env_);
        l[i] = dcl_.process(soft_clip(ol * g));
        r[i] = dcr_.process(soft_clip(or_ * g));
    }
}
}
