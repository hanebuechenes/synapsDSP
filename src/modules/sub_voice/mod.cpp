#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {
constexpr uint32_t SV_PARAM_COUNT = 8u;
static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline double midi_to_hz(int32_t n) { return 440.0 * std::pow(2.0, (clampd(n, 12.0, 84.0) - 69.0) / 12.0); }

struct SubVoiceState {
    double sr = 48000.0;
    double ph_main = 0.0, ph_sub = 0.0, ph_pwm = 0.0;
    double env_amp = 0.0, env_flt = 0.0, gate_lvl = 0.0;
    double trig_vel = 0.0, base_hz = 55.0;
    int gate_active = 0;
    double svf_lp = 0.0, svf_bp = 0.0;
    double dc_l = 0.0, dc_r = 0.0;
    uint32_t rng = 0x243F6A88u;

    float p_pitch = 0.32f, p_wave = 0.35f, p_decay = 0.45f, p_cutoff = 0.42f;
    float p_reso = 0.38f, p_drive = 0.35f, p_sub = 0.65f, p_glide = 0.15f;
    double smooth_hz = 55.0;
};

static inline void sv_reset(SubVoiceState* s, uint64_t seed) {
    if (!s) return;
    s->ph_main = s->ph_sub = s->ph_pwm = 0.0;
    s->env_amp = s->env_flt = s->gate_lvl = s->trig_vel = 0.0;
    s->gate_active = 0;
    s->svf_lp = s->svf_bp = s->dc_l = s->dc_r = 0.0;
    s->smooth_hz = s->base_hz;
    s->rng = seed ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0x243F6A88u) : 0x243F6A88u;
}

static inline void sv_trigger(SubVoiceState* s, double vel, double hz, bool gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 15.0) s->base_hz = clampd(hz, 24.0, 260.0);
    s->env_amp = std::max(s->env_amp * 0.2, v);
    s->env_flt = 0.7 + 0.3 * v;
    s->gate_active = gate ? 1 : s->gate_active;
    s->gate_lvl = gate ? 1.0 : std::max(s->gate_lvl, v);
    if (s->p_glide < 0.08f) s->smooth_hz = s->base_hz;
    s->ph_main = s->ph_sub = 0.0;
}

static inline void sv_set_key(SubVoiceState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (!std::strcmp(k, "pitch") || !std::strcmp(k, "freq") || !std::strcmp(k, "freq_hz")) {
        s->p_pitch = cv; s->base_hz = 28.0 * std::pow(6.0, cv);
    } else if (!std::strcmp(k, "wave") || !std::strcmp(k, "waveform")) s->p_wave = cv;
    else if (!std::strcmp(k, "decay") || !std::strcmp(k, "decay_ms")) s->p_decay = cv;
    else if (!std::strcmp(k, "cutoff") || !std::strcmp(k, "tone")) s->p_cutoff = cv;
    else if (!std::strcmp(k, "reso") || !std::strcmp(k, "resonance")) s->p_reso = cv;
    else if (!std::strcmp(k, "drive")) s->p_drive = cv;
    else if (!std::strcmp(k, "sub")) s->p_sub = cv;
    else if (!std::strcmp(k, "glide") || !std::strcmp(k, "portamento")) s->p_glide = cv;
}

static void sv_render(SubVoiceState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = s->sr > 1000.0 ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;
    const double amp_c = std::exp(-1.0 / ((0.06 + std::pow(s->p_decay, 1.6) * 1.4) * sr));
    const double flt_c = std::exp(-1.0 / ((0.02 + s->p_decay * 0.28) * sr));
    const double glide_a = 1.0 - std::exp(-two_pi * (2.0 + (1.0 - s->p_glide) * 120.0) / sr);
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 350.0 : 40.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 22.0 / sr);
    const double q = clampd(0.92 - 0.72 * s->p_reso, 0.16, 0.95);

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_lvl += gate_a * ((s->gate_active ? 1.0 : 0.0) - s->gate_lvl);
        const double sustain = s->gate_active ? (0.45 * s->gate_lvl * s->trig_vel) : 0.0;
        const double env = std::max(s->env_amp, sustain);
        if (env < 1e-6 && !s->gate_active) {
            s->svf_lp *= 0.99; s->svf_bp *= 0.99; s->dc_l *= 0.99; s->dc_r *= 0.99;
            l[idx] = r[idx] = 0.0f;
            continue;
        }
        s->smooth_hz += glide_a * (s->base_hz - s->smooth_hz);
        s->ph_main += s->smooth_hz / sr; if (s->ph_main >= 1.0) s->ph_main -= std::floor(s->ph_main);
        s->ph_sub  += (s->smooth_hz * 0.5) / sr; if (s->ph_sub >= 1.0) s->ph_sub -= std::floor(s->ph_sub);
        s->ph_pwm  += (0.35 + s->p_wave * 2.5) / sr; if (s->ph_pwm >= 1.0) s->ph_pwm -= std::floor(s->ph_pwm);

        const double sine = std::sin(two_pi * s->ph_main);
        const double saw  = 2.0 * s->ph_main - 1.0;
        const double pw   = 0.25 + 0.25 * std::sin(two_pi * s->ph_pwm);
        const double pulse = (s->ph_main < pw) ? 1.0 : -1.0;
        const double osc = (s->p_wave < 0.5f)
            ? (sine * (1.0 - s->p_wave * 2.0) + saw * (s->p_wave * 2.0))
            : (saw * (1.0 - (s->p_wave - 0.5f) * 2.0) + pulse * ((s->p_wave - 0.5f) * 2.0));
        const double sub = std::sin(two_pi * s->ph_sub);
        const double mix = (osc * (1.0 - 0.45 * s->p_sub) + sub * (0.45 + 0.55 * s->p_sub)) * env;

        const double cut_hz = clampd((65.0 + std::pow(s->p_cutoff, 1.8) * 3200.0) * (0.4 + 2.2 * s->env_flt * s->env_flt), 40.0, sr * 0.42);
        const double f = clampd(two_pi * cut_hz / sr, 0.005, 1.1);
        const double hp = mix - s->svf_lp - q * s->svf_bp;
        s->svf_bp = clampd(s->svf_bp + f * hp, -4.0, 4.0);
        s->svf_lp = clampd(s->svf_lp + f * s->svf_bp, -4.0, 4.0);

        const double drv = 1.0 + 4.8 * s->p_drive;
        double out = std::tanh((s->svf_lp * 0.85 + s->svf_bp * 0.25) * drv) * 0.44;
        s->dc_l += dc_a * (out - s->dc_l);
        out -= s->dc_l;
        const float yf = static_cast<float>(std::isfinite(out) ? clampd(out, -1.0, 1.0) : 0.0);
        l[idx] = r[idx] = yf;
        s->env_amp *= amp_c;
        s->env_flt *= flt_c;
    }
}
} // namespace

struct synaps_dsp_instance { SubVoiceState st; double sr = 48000.0; uint32_t max_block = 4096; float params[SV_PARAM_COUNT] = {0.32f,0.35f,0.45f,0.42f,0.38f,0.35f,0.65f,0.15f}; };
namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[SV_PARAM_COUNT] = {
    {"pitch","Pitch",0.32f},{"wave","Wave / PWM",0.35f},{"decay","Decay",0.45f},{"cutoff","Cutoff",0.42f},
    {"reso","Resonance",0.38f},{"drive","Drive",0.35f},{"sub","Sub Mix",0.65f},{"glide","Glide",0.15f},
};
static void apply_all(synaps_dsp_instance* i){ for (uint32_t k=0;k<SV_PARAM_COUNT;++k) sv_set_key(&i->st,kParams[k].id,i->params[k]); }
}
extern "C" {
static synaps_dsp_status_t w5_create(double sr, uint32_t mb, synaps_dsp_instance** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* i = new synaps_dsp_instance(); i->sr = sr>1000.0?sr:48000.0; i->max_block = mb?mb:4096; i->st.sr = i->sr;
    sv_reset(&i->st, 1337u); apply_all(i); *out = i; return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* i){ delete i; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* i, uint64_t s){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->st.sr=i->sr; sv_reset(&i->st,s); apply_all(i); return SYNAPS_DSP_OK; }
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* i, double sr, uint32_t mb){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->sr=sr>1000.0?sr:48000.0; if(mb) i->max_block=mb; return w5_reset(i,0); }
static void w5_get_io(const synaps_dsp_instance* i, synaps_dsp_io_spec_t* o){ if(!o) return; o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=0; o->mod_outputs=0; o->max_block_size=i?i->max_block:4096; }
static uint32_t w5_pcount(const synaps_dsp_instance*){ return SV_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=SV_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(o,0,sizeof(*o)); o->index=idx; std::snprintf(o->id,sizeof(o->id),"%s",kParams[idx].id); std::snprintf(o->name,sizeof(o->name),"%s",kParams[idx].name);
    std::snprintf(o->group,sizeof(o->group),"SubBass"); o->min_val=0.0f; o->max_val=1.0f; o->default_val=kParams[idx].def; o->step_val=0.01f; o->curve=SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* i, uint32_t idx, float v){
    if(!i||idx>=SV_PARAM_COUNT||!std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    i->params[idx]=clampf(v,0.0f,1.0f); sv_set_key(&i->st,kParams[idx].id,i->params[idx]); return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* i, uint32_t idx){ return (i&&idx<SV_PARAM_COUNT)?i->params[idx]:0.0f; }
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx){
    if(!inst||!ctx||!ctx->audio_out||ctx->num_frames==0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l=ctx->audio_out[0]; float* r=ctx->audio_out[1]?ctx->audio_out[1]:ctx->audio_out[0];
    if(!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n=static_cast<int>(ctx->num_frames);
    std::memset(l,0,sizeof(float)*static_cast<size_t>(n)); if(r!=l) std::memset(r,0,sizeof(float)*static_cast<size_t>(n));
    if(!ctx->events||ctx->num_events==0){ sv_render(&inst->st,l,r,0,n); return SYNAPS_DSP_OK; }
    struct Ev{uint32_t off,ord; synaps_dsp_event_t e;};
    const uint32_t cnt=std::min<uint32_t>(ctx->num_events,256u); Ev arr[256];
    for(uint32_t i=0;i<cnt;++i) arr[i]={std::min(ctx->events[i].sample_offset,ctx->num_frames),i,ctx->events[i]};
    std::sort(arr,arr+cnt,[](const Ev&a,const Ev&b){return a.off!=b.off?a.off<b.off:a.ord<b.ord;});
    uint32_t cur=0;
    for(uint32_t i=0;i<cnt;++i){
        if(arr[i].off>cur){ sv_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(arr[i].off-cur)); cur=arr[i].off; }
        const auto& ev=arr[i].e;
        if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){
            float vel=ev.value>0.0f?ev.value:(ev.data2>0?ev.data2/127.0f:0.85f);
            sv_trigger(&inst->st,vel,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,false);
        } else if(ev.type==SYNAPS_DSP_EVENT_NOTE_OFF){ inst->st.gate_active=0; }
        else if(ev.type==SYNAPS_DSP_EVENT_GATE){
            float g=ev.value!=0.0f?ev.value:static_cast<float>(ev.data2);
            if(g>0.05f) sv_trigger(&inst->st,g,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,true);
            else inst->st.gate_active=0;
        } else if(ev.type==SYNAPS_DSP_EVENT_PITCH_CV){ inst->params[0]=clampf(ev.value,0.0f,1.0f); sv_set_key(&inst->st,"pitch",inst->params[0]); }
        else if(ev.type==SYNAPS_DSP_EVENT_CC&&ev.data1>=0&&static_cast<uint32_t>(ev.data1)<SV_PARAM_COUNT){
            uint32_t s=static_cast<uint32_t>(ev.data1); inst->params[s]=clampf(ev.value,0.0f,1.0f); sv_set_key(&inst->st,kParams[s].id,inst->params[s]);
        }
    }
    if(cur<ctx->num_frames) sv_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(ctx->num_frames-cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void){
    static const synaps_dsp_api_t api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,&w5_create,&w5_destroy,&w5_reset,&w5_set_sr,&w5_get_io,&w5_pcount,&w5_pinfo,&w5_set_param,&w5_get_param,&w5_process};
    return &api;
}
}
