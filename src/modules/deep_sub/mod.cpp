#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {
constexpr uint32_t DS_PARAM_COUNT = 8u;
static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline double midi_to_hz(int32_t n) { return 440.0 * std::pow(2.0, (clampd(n, 12.0, 84.0) - 69.0) / 12.0); }

struct DeepSubState {
    double sr = 48000.0;
    double ph_a = 0.0, ph_b = 0.0, ph_sub = 0.0;
    double env_amp = 0.0, env_flt = 0.0, gate_lvl = 0.0;
    double trig_vel = 0.0, base_hz = 43.65; // F1
    int gate_active = 0;
    double lp1 = 0.0, lp2 = 0.0, dc_l = 0.0, dc_r = 0.0;

    float p_note = 0.22f, p_decay = 0.68f, p_warmth = 0.42f, p_cutoff = 0.36f;
    float p_reso = 0.32f, p_detune = 0.24f, p_sub = 0.78f, p_level = 0.80f;
};

static inline void ds_reset(DeepSubState* s, uint64_t seed) {
    if (!s) return;
    (void)seed;
    s->ph_a = s->ph_b = s->ph_sub = 0.0;
    s->env_amp = s->env_flt = s->gate_lvl = s->trig_vel = 0.0;
    s->gate_active = 0;
    s->lp1 = s->lp2 = s->dc_l = s->dc_r = 0.0;
}

static inline void ds_trigger(DeepSubState* s, double vel, double hz, bool gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 15.0) s->base_hz = clampd(hz, 22.0, 220.0);
    s->env_amp = std::max(s->env_amp * 0.25, v);
    s->env_flt = 0.60 + 0.40 * v;
    s->gate_active = gate ? 1 : s->gate_active;
    s->gate_lvl = gate ? 1.0 : std::max(s->gate_lvl, v);
    s->ph_a = s->ph_b = s->ph_sub = 0.0;
}

static inline void ds_set_key(DeepSubState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (!std::strcmp(k, "note") || !std::strcmp(k, "pitch") || !std::strcmp(k, "freq")) {
        s->p_note = cv; s->base_hz = 26.0 * std::pow(5.5, cv);
    } else if (!std::strcmp(k, "decay")) s->p_decay = cv;
    else if (!std::strcmp(k, "warmth") || !std::strcmp(k, "drive")) s->p_warmth = cv;
    else if (!std::strcmp(k, "cutoff") || !std::strcmp(k, "tone")) s->p_cutoff = cv;
    else if (!std::strcmp(k, "reso")) s->p_reso = cv;
    else if (!std::strcmp(k, "detune")) s->p_detune = cv;
    else if (!std::strcmp(k, "sub")) s->p_sub = cv;
    else if (!std::strcmp(k, "level")) s->p_level = cv;
}

static void ds_render(DeepSubState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = s->sr > 1000.0 ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;
    const double amp_c = std::exp(-1.0 / ((0.12 + std::pow(s->p_decay, 1.55) * 2.2) * sr));
    const double flt_c = std::exp(-1.0 / ((0.03 + s->p_decay * 0.45) * sr));
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 260.0 : 30.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 18.0 / sr);
    const double det_ratio = 1.0 + 0.018 * s->p_detune;
    const double fb_k = 0.15 + 0.65 * s->p_reso;

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_lvl += gate_a * ((s->gate_active ? 1.0 : 0.0) - s->gate_lvl);
        const double sustain = s->gate_active ? (0.55 * s->gate_lvl * s->trig_vel) : 0.0;
        const double env = std::max(s->env_amp, sustain);
        if (env < 1e-6 && !s->gate_active) {
            s->lp1 *= 0.99; s->lp2 *= 0.99; s->dc_l *= 0.99; s->dc_r *= 0.99;
            l[idx] = r[idx] = 0.0f;
            continue;
        }
        s->ph_a   += s->base_hz / sr; if (s->ph_a >= 1.0) s->ph_a -= std::floor(s->ph_a);
        s->ph_b   += (s->base_hz * det_ratio) / sr; if (s->ph_b >= 1.0) s->ph_b -= std::floor(s->ph_b);
        s->ph_sub += (s->base_hz * 0.5) / sr; if (s->ph_sub >= 1.0) s->ph_sub -= std::floor(s->ph_sub);

        const double core_l = 0.5 * (std::sin(two_pi * s->ph_a) + 0.4 * std::tanh(2.5 * std::sin(two_pi * s->ph_a)));
        const double core_r = 0.5 * (std::sin(two_pi * s->ph_b) + 0.4 * std::tanh(2.5 * std::sin(two_pi * s->ph_b)));
        const double sub = std::sin(two_pi * s->ph_sub);

        const double cut_hz = clampd((55.0 + std::pow(s->p_cutoff, 1.85) * 1800.0) * (0.5 + 1.8 * s->env_flt * s->env_flt), 35.0, sr * 0.40);
        const double a = 1.0 - std::exp(-two_pi * cut_hz / sr);
        const double in_l = (core_l * (1.0 - 0.5 * s->p_sub) + sub * (0.4 + 0.6 * s->p_sub)) * env - fb_k * s->lp2;
        const double in_r = (core_r * (1.0 - 0.5 * s->p_sub) + sub * (0.4 + 0.6 * s->p_sub)) * env - fb_k * s->lp2;
        s->lp1 += a * (in_l - s->lp1);
        s->lp2 += a * (s->lp1 - s->lp2);
        const double warm = 1.0 + 3.6 * s->p_warmth;
        double out_l = std::tanh(s->lp2 * warm) * 0.85 * s->p_level;
        double out_r = std::tanh((in_r * 0.35 + s->lp2 * 0.65) * warm) * 0.85 * s->p_level;
        s->dc_l += dc_a * (out_l - s->dc_l);
        s->dc_r += dc_a * (out_r - s->dc_r);
        out_l -= s->dc_l; out_r -= s->dc_r;
        l[idx] = static_cast<float>(std::isfinite(out_l) ? clampd(out_l, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(out_r) ? clampd(out_r, -1.0, 1.0) : 0.0);
        s->env_amp *= amp_c; s->env_flt *= flt_c;
    }
}
} // namespace

struct synaps_dsp_instance { DeepSubState st; double sr = 48000.0; uint32_t max_block = 4096; float params[DS_PARAM_COUNT] = {0.22f,0.68f,0.42f,0.36f,0.32f,0.24f,0.78f,0.80f}; };
namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[DS_PARAM_COUNT] = {
    {"note","Note / Pitch",0.22f},{"decay","Decay",0.68f},{"warmth","Warmth",0.42f},{"cutoff","Cutoff",0.36f},
    {"reso","Reso",0.32f},{"detune","Detune",0.24f},{"sub","Sub Level",0.78f},{"level","Output Level",0.80f},
};
static void apply_all(synaps_dsp_instance* i){ for(uint32_t k=0;k<DS_PARAM_COUNT;++k) ds_set_key(&i->st,kParams[k].id,i->params[k]); }
}
extern "C" {
static synaps_dsp_status_t w5_create(double sr, uint32_t mb, synaps_dsp_instance** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* i=new synaps_dsp_instance(); i->sr=sr>1000.0?sr:48000.0; i->max_block=mb?mb:4096; i->st.sr=i->sr;
    ds_reset(&i->st,1337u); apply_all(i); *out=i; return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* i){ delete i; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* i, uint64_t s){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->st.sr=i->sr; ds_reset(&i->st,s); apply_all(i); return SYNAPS_DSP_OK; }
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* i, double sr, uint32_t mb){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->sr=sr>1000.0?sr:48000.0; if(mb) i->max_block=mb; return w5_reset(i,0); }
static void w5_get_io(const synaps_dsp_instance* i, synaps_dsp_io_spec_t* o){ if(!o) return; o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=0; o->mod_outputs=0; o->max_block_size=i?i->max_block:4096; }
static uint32_t w5_pcount(const synaps_dsp_instance*){ return DS_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=DS_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(o,0,sizeof(*o)); o->index=idx; std::snprintf(o->id,sizeof(o->id),"%s",kParams[idx].id); std::snprintf(o->name,sizeof(o->name),"%s",kParams[idx].name);
    std::snprintf(o->group,sizeof(o->group),"DeepSub"); o->min_val=0.0f; o->max_val=1.0f; o->default_val=kParams[idx].def; o->step_val=0.01f; o->curve=SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* i, uint32_t idx, float v){
    if(!i||idx>=DS_PARAM_COUNT||!std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    i->params[idx]=clampf(v,0.0f,1.0f); ds_set_key(&i->st,kParams[idx].id,i->params[idx]); return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* i, uint32_t idx){ return (i&&idx<DS_PARAM_COUNT)?i->params[idx]:0.0f; }
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx){
    if(!inst||!ctx||!ctx->audio_out||ctx->num_frames==0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l=ctx->audio_out[0]; float* r=ctx->audio_out[1]?ctx->audio_out[1]:ctx->audio_out[0];
    if(!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n=static_cast<int>(ctx->num_frames);
    std::memset(l,0,sizeof(float)*static_cast<size_t>(n)); if(r!=l) std::memset(r,0,sizeof(float)*static_cast<size_t>(n));
    if(!ctx->events||ctx->num_events==0){ ds_render(&inst->st,l,r,0,n); return SYNAPS_DSP_OK; }
    struct Ev{uint32_t off,ord; synaps_dsp_event_t e;};
    const uint32_t cnt=std::min<uint32_t>(ctx->num_events,256u); Ev arr[256];
    for(uint32_t i=0;i<cnt;++i) arr[i]={std::min(ctx->events[i].sample_offset,ctx->num_frames),i,ctx->events[i]};
    std::sort(arr,arr+cnt,[](const Ev&a,const Ev&b){return a.off!=b.off?a.off<b.off:a.ord<b.ord;});
    uint32_t cur=0;
    for(uint32_t i=0;i<cnt;++i){
        if(arr[i].off>cur){ ds_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(arr[i].off-cur)); cur=arr[i].off; }
        const auto& ev=arr[i].e;
        if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){
            float vel=ev.value>0.0f?ev.value:(ev.data2>0?ev.data2/127.0f:0.85f);
            ds_trigger(&inst->st,vel,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,false);
        } else if(ev.type==SYNAPS_DSP_EVENT_NOTE_OFF){ inst->st.gate_active=0; }
        else if(ev.type==SYNAPS_DSP_EVENT_GATE){
            float g=ev.value!=0.0f?ev.value:static_cast<float>(ev.data2);
            if(g>0.05f) ds_trigger(&inst->st,g,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,true);
            else inst->st.gate_active=0;
        } else if(ev.type==SYNAPS_DSP_EVENT_PITCH_CV){ inst->params[0]=clampf(ev.value,0.0f,1.0f); ds_set_key(&inst->st,"note",inst->params[0]); }
        else if(ev.type==SYNAPS_DSP_EVENT_CC&&ev.data1>=0&&static_cast<uint32_t>(ev.data1)<DS_PARAM_COUNT){
            uint32_t s=static_cast<uint32_t>(ev.data1); inst->params[s]=clampf(ev.value,0.0f,1.0f); ds_set_key(&inst->st,kParams[s].id,inst->params[s]);
        }
    }
    if(cur<ctx->num_frames) ds_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(ctx->num_frames-cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void){
    static const synaps_dsp_api_t api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,&w5_create,&w5_destroy,&w5_reset,&w5_set_sr,&w5_get_io,&w5_pcount,&w5_pinfo,&w5_set_param,&w5_get_param,&w5_process};
    return &api;
}
}
