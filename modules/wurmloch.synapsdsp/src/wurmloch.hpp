#pragma once
#include <array>
#include <cstdint>
#include <cstddef>
namespace synaps::dsp::wurmloch {
enum class Topology : uint8_t { SerieTief=0, ParallelKern=1, KreuzFmSchleife=2, SpulenResonator=3, WurmlochBruecke=4, SchwarmParaphon=5 };
enum class TrigMode : uint8_t { HybridBlend=0, SeedJump=1, SeqRing=2 };
struct PlockSlot { float pitch_semi=0, fm_index=0, smear=0, topo_bias=0; };
struct Params { float core_mix=0.5f, pitch_semi=0, paraphony_spread=0.15f; uint8_t topology_id=0; float topo_morph=0, feedback_amt=0.25f; uint8_t trig_mode=0; uint32_t seed_base=0x57524D31u; float drift_amt=0.2f, plock_depth=0.5f, phase_smear=0.35f, ms_width=1.15f, sub_mono_hz=120, gain=0.85f; };
struct Allpass1 { float z1=0; float process(float x, float c) noexcept; void reset() noexcept { z1=0; } };
struct DcBlocker { float x1=0, y1=0; float process(float x, float r=0.995f) noexcept; void reset() noexcept { x1=y1=0; } };
class WurmlochModule {
public:
  static constexpr size_t kNumVoices=4, kPlockSlots=8, kAllpassStages=6;
  void prepare(double sr, size_t max_blk) noexcept; void reset() noexcept;
  void set_params(const Params& p) noexcept { params_=p; }
  void trigger(bool on, float vel=1.0f, uint32_t seed=0) noexcept;
  void process_block(float* l, float* r, size_t n) noexcept;
private:
  static uint32_t xorshift32(uint32_t& s) noexcept; static float hash_unit(uint32_t h) noexcept; static float soft_clip(float x) noexcept;
  void advance_trigger(float vel, uint32_t seed) noexcept;
  void render_core(float freq, float fm, float chaos, float& l, float& r) noexcept;
  void apply_topology(float& l, float& r, float sub_mono) noexcept;
  void apply_smear(float& l, float& r, float amt) noexcept;
  void apply_ms_sub(float& l, float& r) noexcept;
  double sr_=48000.0; Params params_{}; uint32_t rng_=0x57524D31u, trig_cnt_=0; size_t cursor_=0;
  std::array<PlockSlot, kPlockSlots> ring_{}; float env_=0, vel_=1, slip_=0;
  std::array<double, kNumVoices> ph_{}, fm_ph_{}; double lx_=0.1, ly_=0, lz_=0; float fbl_=0, fbr_=0;
  std::array<Allpass1, kAllpassStages> apl_{}, apr_{}; float subl_=0, subr_=0; DcBlocker dcl_{}, dcr_{};
};
}
