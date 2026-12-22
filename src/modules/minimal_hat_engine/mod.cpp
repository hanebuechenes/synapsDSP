#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {
constexpr uint32_t MH_PARAM_COUNT = 8u;
static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline double midi_to_hz(int32_t n) { return 440.0 * std::pow(2.0, (clampd(n, 24.0, 108.0) - 69.0) / 12.0); }

struct MinimalHatState {
    double sr = 48000.0;
    double ph[6]{};
    double env_closed = 0.0, env_open = 0.0, gate_lvl = 0.0;
    double trig_vel = 0.0, base_hz = 6200.0;
    int gate_active = 0;
    double hp_l = 0.0, hp_r = 0.0, bp_l = 0.0, bp_r = 0.0, dc_l = 0.0, dc_r = 0.0;
    uint32_t rng = 0x51A7A711u;

    float p_pitch = 0.48f, p_decay = 0.22f, p_open = 0.30f, p_cutoff = 0.62f;
    float p_reso = 0.34f, p_drive = 0.20f, p_pan = 0.50f, p_level = 0.66f;
};

static inline double noise_fast(MinimalHatState* s) {
    uint32_t x = s->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; s->rng = x;
    return static_cast<double>(x) / 2147483648.0 - 1.0;
}

static inline void mh_reset(MinimalHatState* s, uint64_t seed) {
    if (!s) return;
    std::memset(s->ph, 0, sizeof(s->ph));
    s->env_closed = s->env_open = s->gate_lvl = s->trig_vel = 0.0;
    s->gate_active = 0;
    s->hp_l = s->hp_r = s->bp_l = s->bp_r = s->dc_l = s->dc_r = 0.0;
    s->rng = seed ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0x51A7A711u) : 0x51A7A711u;
}

static inline void mh_trigger(MinimalHatState* s, double vel, double hz, bool gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 80.0) s->base_hz = clampd(hz * 20.0, 1800.0, 13000.0);
    if (gate && s->p_open > 0.55f) {
        s->env_open = std::max(s->env_open * 0.35, v);
        s->env_closed = std::max(s->env_closed * 0.2, 0.45 * v);
    } else {
        s->env_closed = std::max(s->env_closed * 0.15, v);
        s->env_open *= 0.12;
    }
    s->gate_active = gate ? 1 : s->gate_active;
    s->gate_lvl = gate ? 1.0 : std::max(s->gate_lvl, v);
}

static inline void mh_set_key(MinimalHatState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (!std::strcmp(k, "pitch") || !std::strcmp(k, "freq")) { s->p_pitch = cv; s->base_hz = 2200.0 * std::pow(4.8, cv); }
    else if (!std::strcmp(k, "decay")) s->p_decay = cv;
    else if (!std::strcmp(k, "open")) s->p_open = cv;
    else if (!std::strcmp(k, "cutoff") || !std::strcmp(k, "tone")) s->p_cutoff = cv;
    else if (!std::strcmp(k, "reso")) s->p_reso = cv;
    else if (!std::strcmp(k, "drive")) s->p_drive = cv;
    else if (!std::strcmp(k, "pan") || !std::strcmp(k, "width")) s->p_pan = cv;
    else if (!std::strcmp(k, "level")) s->p_level = cv;
}

static void mh_render(MinimalHatState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = s->sr > 1000.0 ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;
    const double c_dec = std::exp(-1.0 / ((0.015 + std::pow(s->p_decay, 1.4) * 0.22) * sr));
    const double o_dec = std::exp(-1.0 / ((0.08 + std::pow(s->p_decay, 1.55) * 1.15) * sr));
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 420.0 : 50.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 30.0 / sr);
    const double hp_a = 1.0 - std::exp(-two_pi * clampd(1500.0 + s->p_cutoff * 6800.0, 1400.0, sr * 0.40) / sr);
    const double bp_a = 1.0 - std::exp(-two_pi * clampd(2200.0 + s->p_cutoff * 8500.0, 2000.0, sr * 0.46) / sr);
    static constexpr double ratios[6] = {0.63, 0.81, 1.00, 1.24, 1.57, 1.93};
    const double pan_l = std::cos(s->p_pan * 1.5707963);
    const double pan_r = std::sin(s->p_pan * 1.5707963);

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_lvl += gate_a * ((s->gate_active ? 1.0 : 0.0) - s->gate_lvl);
        const double env = std::max({s->env_closed, s->env_open * s->p_open, s->gate_active ? 0.06 * s->gate_lvl * s->trig_vel : 0.0});
        if (env < 1e-6 && !s->gate_active) {
            s->hp_l *= 0.96; s->hp_r *= 0.96; s->bp_l *= 0.96; s->bp_r *= 0.96; s->dc_l *= 0.99; s->dc_r *= 0.99;
            l[idx] = r[idx] = 0.0f;
            continue;
        }
        double ring = 0.0;
        for (int k = 0; k < 6; ++k) {
            const double f = clampd(s->base_hz * ratios[k], 400.0, sr * 0.46);
            s->ph[k] += f / sr;
            if (s->ph[k] >= 1.0) s->ph[k] -= std::floor(s->ph[k]);
            ring += (s->ph[k] < 0.5 ? 1.0 : -1.0) * 0.18;
        }
        const double n = noise_fast(s);
        const double raw = (ring * 0.65 + n * 0.55) * env;
        const double sat = std::tanh(raw * (1.0 + 3.0 * s->p_drive));
        s->bp_l += bp_a * (sat - s->bp_l);
        s->bp_r += bp_a * (std::tanh((raw + 0.12 * n) * (1.0 + 3.0 * s->p_drive)) - s->bp_r);
        s->hp_l += hp_a * (s->bp_l - s->hp_l);
        s->hp_r += hp_a * (s->bp_r - s->hp_r);
        double out_l = (s->bp_l - s->hp_l) * 0.72 * pan_l * s->p_level;
        double out_r = (s->bp_r - s->hp_r) * 0.72 * pan_r * s->p_level;
        s->dc_l += dc_a * (out_l - s->dc_l);
        s->dc_r += dc_a * (out_r - s->dc_r);
        out_l -= s->dc_l; out_r -= s->dc_r;
        l[idx] = static_cast<float>(std::isfinite(out_l) ? clampd(out_l, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(out_r) ? clampd(out_r, -1.0, 1.0) : 0.0);
        s->env_closed *= c_dec;
        s->env_open *= o_dec;
    }
}
} // namespace

struct synaps_dsp_instance { MinimalHatState st; double sr = 48000.0; uint32_t max_block = 4096; float params[MH_PARAM_COUNT] = {0.48f,0.22f,0.30f,0.62f,0.34f,0.20f,0.50f,0.66f}; };
namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[MH_PARAM_COUNT] = {
    {"pitch","Pitch",0.48f},{"decay","Decay",0.22f},{"open","Open Mix",0.30f},{"cutoff","Cutoff",0.62f},
    {"reso","Reso",0.34f},{"drive","Drive",0.20f},{"pan","Pan",0.50f},{"level","Level",0.66f},
};
static void apply_all(synaps_dsp_instance* i){ for(uint32_t k=0;k<MH_PARAM_COUNT;++k) mh_set_key(&i->st,kParams[k].id,i->params[k]); }
}
extern "C" {
static synaps_dsp_status_t w5_create(double sr, uint32_t mb, synaps_dsp_instance** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* i=new synaps_dsp_instance(); i->sr=sr>1000.0?sr:48000.0; i->max_block=mb?mb:4096; i->st.sr=i->sr;
    mh_reset(&i->st,1337u); apply_all(i); *out=i; return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* i){ delete i; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* i, uint64_t s){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->st.sr=i->sr; mh_reset(&i->st,s); apply_all(i); return SYNAPS_DSP_OK; }
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* i, double sr, uint32_t mb){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->sr=sr>1000.0?sr:48000.0; if(mb) i->max_block=mb; return w5_reset(i,0); }
static void w5_get_io(const synaps_dsp_instance* i, synaps_dsp_io_spec_t* o){ if(!o) return; o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=0; o->mod_outputs=0; o->max_block_size=i?i->max_block:4096; }
static uint32_t w5_pcount(const synaps_dsp_instance*){ return MH_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=MH_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(o,0,sizeof(*o)); o->index=idx; std::snprintf(o->id,sizeof(o->id),"%s",kParams[idx].id); std::snprintf(o->name,sizeof(o->name),"%s",kParams[idx].name);
    std::snprintf(o->group,sizeof(o->group),"MinimalHat"); o->min_val=0.0f; o->max_val=1.0f; o->default_val=kParams[idx].def; o->step_val=0.01f; o->curve=SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* i, uint32_t idx, float v){
    if(!i||idx>=MH_PARAM_COUNT||!std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    i->params[idx]=clampf(v,0.0f,1.0f); mh_set_key(&i->st,kParams[idx].id,i->params[idx]); return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* i, uint32_t idx){ return (i&&idx<MH_PARAM_COUNT)?i->params[idx]:0.0f; }
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx){
    if(!inst||!ctx||!ctx->audio_out||ctx->num_frames==0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l=ctx->audio_out[0]; float* r=ctx->audio_out[1]?ctx->audio_out[1]:ctx->audio_out[0];
    if(!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n=static_cast<int>(ctx->num_frames);
    std::memset(l,0,sizeof(float)*static_cast<size_t>(n)); if(r!=l) std::memset(r,0,sizeof(float)*static_cast<size_t>(n));
    if(!ctx->events||ctx->num_events==0){ mh_render(&inst->st,l,r,0,n); return SYNAPS_DSP_OK; }
    struct Ev{uint32_t off,ord; synaps_dsp_event_t e;};
    const uint32_t cnt=std::min<uint32_t>(ctx->num_events,256u); Ev arr[256];
    for(uint32_t i=0;i<cnt;++i) arr[i]={std::min(ctx->events[i].sample_offset,ctx->num_frames),i,ctx->events[i]};
    std::sort(arr,arr+cnt,[](const Ev&a,const Ev&b){return a.off!=b.off?a.off<b.off:a.ord<b.ord;});
    uint32_t cur=0;
    for(uint32_t i=0;i<cnt;++i){
        if(arr[i].off>cur){ mh_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(arr[i].off-cur)); cur=arr[i].off; }
        const auto& ev=arr[i].e;
        if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){
            float vel=ev.value>0.0f?ev.value:(ev.data2>0?ev.data2/127.0f:0.85f);
            mh_trigger(&inst->st,vel,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,false);
        } else if(ev.type==SYNAPS_DSP_EVENT_NOTE_OFF){ inst->st.gate_active=0; }
        else if(ev.type==SYNAPS_DSP_EVENT_GATE){
            float g=ev.value!=0.0f?ev.value:static_cast<float>(ev.data2);
            if(g>0.05f) mh_trigger(&inst->st,g,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,true);
            else inst->st.gate_active=0;
        } else if(ev.type==SYNAPS_DSP_EVENT_CC&&ev.data1>=0&&static_cast<uint32_t>(ev.data1)<MH_PARAM_COUNT){
            uint32_t s=static_cast<uint32_t>(ev.data1); inst->params[s]=clampf(ev.value,0.0f,1.0f); mh_set_key(&inst->st,kParams[s].id,inst->params[s]);
        }
    }
    if(cur<ctx->num_frames) mh_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(ctx->num_frames-cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void){
    static const synaps_dsp_api_t api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,&w5_create,&w5_destroy,&w5_reset,&w5_set_sr,&w5_get_io,&w5_pcount,&w5_pinfo,&w5_set_param,&w5_get_param,&w5_process};
    return &api;
}
}
