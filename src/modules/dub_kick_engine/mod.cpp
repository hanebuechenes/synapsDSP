#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "synaps_dsp.h"

namespace {
constexpr uint32_t DK_PARAM_COUNT = 8u;
static inline double clampd(double x, double lo, double hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline float clampf(float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); }
static inline double midi_to_hz(int32_t n) { return 440.0 * std::pow(2.0, (clampd(n, 24.0, 96.0) - 69.0) / 12.0); }

struct DubKickState {
    double sr = 48000.0;
    double ph_body = 0.0, ph_sub = 0.0;
    double env_amp = 0.0, env_pit = 0.0, env_clk = 0.0, gate_lvl = 0.0;
    double trig_vel = 0.0, base_hz = 50.0;
    int gate_active = 0;
    double lp_flt = 0.0, dc_l = 0.0, dc_r = 0.0;
    double echo_l[4096]{}, echo_r[4096]{};
    int e_idx = 0;
    uint32_t rng = 0x85EBCA6Bu;

    float p_pitch = 0.28f, p_decay = 0.56f, p_sweep = 0.62f, p_dub = 0.45f;
    float p_drive = 0.48f, p_sub = 0.66f, p_click = 0.22f, p_chord = 0.30f;
};

static inline double noise_fast(DubKickState* s) {
    uint32_t x = s->rng; x ^= x << 13; x ^= x >> 17; x ^= x << 5; s->rng = x;
    return static_cast<double>(x) / 2147483648.0 - 1.0;
}

static inline void dk_reset(DubKickState* s, uint64_t seed) {
    if (!s) return;
    s->ph_body = s->ph_sub = 0.0;
    s->env_amp = s->env_pit = s->env_clk = s->gate_lvl = s->trig_vel = 0.0;
    s->gate_active = 0;
    s->lp_flt = s->dc_l = s->dc_r = 0.0;
    std::memset(s->echo_l, 0, sizeof(s->echo_l));
    std::memset(s->echo_r, 0, sizeof(s->echo_r));
    s->e_idx = 0;
    s->rng = seed ? static_cast<uint32_t>(seed ^ (seed >> 32) ^ 0x85EBCA6Bu) : 0x85EBCA6Bu;
}

static inline void dk_trigger(DubKickState* s, double vel, double hz, bool gate) {
    const double v = clampd(vel, 0.05, 1.0);
    s->trig_vel = v;
    if (hz > 20.0) s->base_hz = clampd(hz, 32.0, 140.0);
    s->env_amp = std::max(s->env_amp * 0.25, v);
    s->env_pit = 0.65 + 0.35 * v;
    s->env_clk = v;
    s->gate_active = gate ? 1 : s->gate_active;
    s->gate_lvl = gate ? 1.0 : std::max(s->gate_lvl, v);
    s->ph_body = s->ph_sub = 0.0;
}

static inline void dk_set_key(DubKickState* s, const char* k, float v) {
    if (!s || !k || !std::isfinite(v)) return;
    const float cv = clampf(v, 0.0f, 1.0f);
    if (!std::strcmp(k, "pitch") || !std::strcmp(k, "freq")) { s->p_pitch = cv; s->base_hz = 34.0 + cv * 56.0; }
    else if (!std::strcmp(k, "decay")) s->p_decay = cv;
    else if (!std::strcmp(k, "sweep") || !std::strcmp(k, "punch")) s->p_sweep = cv;
    else if (!std::strcmp(k, "dub") || !std::strcmp(k, "space")) s->p_dub = cv;
    else if (!std::strcmp(k, "drive")) s->p_drive = cv;
    else if (!std::strcmp(k, "sub")) s->p_sub = cv;
    else if (!std::strcmp(k, "click")) s->p_click = cv;
    else if (!std::strcmp(k, "chord")) s->p_chord = cv;
}

static void dk_render(DubKickState* s, float* l, float* r, int start, int count) {
    if (!s || !l || !r || count <= 0) return;
    const double sr = s->sr > 1000.0 ? s->sr : 48000.0;
    const double two_pi = 6.283185307179586;
    const double amp_c = std::exp(-1.0 / ((0.09 + std::pow(s->p_decay, 1.55) * 1.15) * sr));
    const double pit_c = std::exp(-1.0 / ((0.014 + (1.0 - s->p_sweep * 0.6) * 0.035) * sr));
    const double clk_c = std::exp(-1.0 / (0.005 * sr));
    const double gate_a = 1.0 - std::exp(-two_pi * (s->gate_active ? 380.0 : 40.0) / sr);
    const double dc_a = 1.0 - std::exp(-two_pi * 20.0 / sr);
    const int tap_l = 640 + static_cast<int>(s->p_dub * 1800.0);
    const int tap_r = 960 + static_cast<int>(s->p_dub * 2100.0);
    const double fb = (s->env_amp > 1e-6 || s->gate_active) ? (0.15 + 0.42 * s->p_dub) : 0.0;

    for (int i = 0; i < count; ++i) {
        const int idx = start + i;
        s->gate_lvl += gate_a * ((s->gate_active ? 1.0 : 0.0) - s->gate_lvl);
        const double env = std::max(s->env_amp, s->gate_active ? 0.12 * s->gate_lvl * s->trig_vel : 0.0);
        const double f_inst = clampd(s->base_hz + (75.0 + 210.0 * s->p_sweep) * s->env_pit * s->env_pit, 24.0, sr * 0.40);

        s->ph_body += f_inst / sr; if (s->ph_body >= 1.0) s->ph_body -= std::floor(s->ph_body);
        s->ph_sub  += (f_inst * 0.5) / sr; if (s->ph_sub >= 1.0) s->ph_sub -= std::floor(s->ph_sub);

        const double body = std::sin(two_pi * s->ph_body) * env;
        const double sub  = std::sin(two_pi * s->ph_sub) * env * (0.35 + 0.75 * s->p_sub);
        const double dub_chord = (0.5 * std::sin(two_pi * s->ph_body * 3.0) + 0.35 * std::sin(two_pi * s->ph_body * 3.75)) * env * s->p_chord * 0.22;
        const double click = noise_fast(s) * s->env_clk * s->p_click * 0.45;

        const double cut_a = 1.0 - std::exp(-two_pi * (140.0 + 2400.0 * env * env) / sr);
        s->lp_flt += cut_a * ((body + sub + dub_chord + click) - s->lp_flt);
        const double dry = std::tanh(s->lp_flt * (1.2 + 4.2 * s->p_drive)) * 0.46;

        const double el = s->echo_l[(s->e_idx + 4096 - tap_l) & 4095];
        const double er = s->echo_r[(s->e_idx + 4096 - tap_r) & 4095];
        s->echo_l[s->e_idx] = std::tanh(dry * 0.75 + er * fb);
        s->echo_r[s->e_idx] = std::tanh(dry * 0.65 + el * fb);
        s->e_idx = (s->e_idx + 1) & 4095;

        double out_l = dry + s->p_dub * 0.45 * el;
        double out_r = dry + s->p_dub * 0.45 * er;
        s->dc_l += dc_a * (out_l - s->dc_l);
        s->dc_r += dc_a * (out_r - s->dc_r);
        out_l -= s->dc_l; out_r -= s->dc_r;

        l[idx] = static_cast<float>(std::isfinite(out_l) ? clampd(out_l, -1.0, 1.0) : 0.0);
        r[idx] = static_cast<float>(std::isfinite(out_r) ? clampd(out_r, -1.0, 1.0) : 0.0);
        s->env_amp *= amp_c; s->env_pit *= pit_c; s->env_clk *= clk_c;
    }
}
} // namespace

struct synaps_dsp_instance { DubKickState st; double sr = 48000.0; uint32_t max_block = 4096; float params[DK_PARAM_COUNT] = {0.28f,0.56f,0.62f,0.45f,0.48f,0.66f,0.22f,0.30f}; };
namespace {
struct ParamSpec { const char* id; const char* name; float def; };
constexpr ParamSpec kParams[DK_PARAM_COUNT] = {
    {"pitch","Pitch",0.28f},{"decay","Decay",0.56f},{"sweep","Sweep",0.62f},{"dub","Dub Echo",0.45f},
    {"drive","Drive",0.48f},{"sub","Sub Level",0.66f},{"click","Click",0.22f},{"chord","Dub Chord",0.30f},
};
static void apply_all(synaps_dsp_instance* i){ for(uint32_t k=0;k<DK_PARAM_COUNT;++k) dk_set_key(&i->st,kParams[k].id,i->params[k]); }
}
extern "C" {
static synaps_dsp_status_t w5_create(double sr, uint32_t mb, synaps_dsp_instance** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG;
    auto* i=new synaps_dsp_instance(); i->sr=sr>1000.0?sr:48000.0; i->max_block=mb?mb:4096; i->st.sr=i->sr;
    dk_reset(&i->st,1337u); apply_all(i); *out=i; return SYNAPS_DSP_OK;
}
static void w5_destroy(synaps_dsp_instance* i){ delete i; }
static synaps_dsp_status_t w5_reset(synaps_dsp_instance* i, uint64_t s){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->st.sr=i->sr; dk_reset(&i->st,s); apply_all(i); return SYNAPS_DSP_OK; }
static synaps_dsp_status_t w5_set_sr(synaps_dsp_instance* i, double sr, uint32_t mb){ if(!i) return SYNAPS_DSP_ERR_INVALID_ARG; i->sr=sr>1000.0?sr:48000.0; if(mb) i->max_block=mb; return w5_reset(i,0); }
static void w5_get_io(const synaps_dsp_instance* i, synaps_dsp_io_spec_t* o){ if(!o) return; o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=0; o->mod_outputs=0; o->max_block_size=i?i->max_block:4096; }
static uint32_t w5_pcount(const synaps_dsp_instance*){ return DK_PARAM_COUNT; }
static synaps_dsp_status_t w5_pinfo(const synaps_dsp_instance*, uint32_t idx, synaps_dsp_param_info_t* o){
    if(!o||idx>=DK_PARAM_COUNT) return SYNAPS_DSP_ERR_INVALID_ARG;
    std::memset(o,0,sizeof(*o)); o->index=idx; std::snprintf(o->id,sizeof(o->id),"%s",kParams[idx].id); std::snprintf(o->name,sizeof(o->name),"%s",kParams[idx].name);
    std::snprintf(o->group,sizeof(o->group),"DubKick"); o->min_val=0.0f; o->max_val=1.0f; o->default_val=kParams[idx].def; o->step_val=0.01f; o->curve=SYNAPS_DSP_CURVE_LINEAR;
    return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t w5_set_param(synaps_dsp_instance* i, uint32_t idx, float v){
    if(!i||idx>=DK_PARAM_COUNT||!std::isfinite(v)) return SYNAPS_DSP_ERR_INVALID_ARG;
    i->params[idx]=clampf(v,0.0f,1.0f); dk_set_key(&i->st,kParams[idx].id,i->params[idx]); return SYNAPS_DSP_OK;
}
static float w5_get_param(const synaps_dsp_instance* i, uint32_t idx){ return (i&&idx<DK_PARAM_COUNT)?i->params[idx]:0.0f; }
static synaps_dsp_status_t w5_process(synaps_dsp_instance* inst, const synaps_dsp_process_ctx_t* ctx){
    if(!inst||!ctx||!ctx->audio_out||ctx->num_frames==0) return SYNAPS_DSP_ERR_INVALID_ARG;
    float* l=ctx->audio_out[0]; float* r=ctx->audio_out[1]?ctx->audio_out[1]:ctx->audio_out[0];
    if(!l) return SYNAPS_DSP_ERR_INVALID_ARG;
    const int n=static_cast<int>(ctx->num_frames);
    std::memset(l,0,sizeof(float)*static_cast<size_t>(n)); if(r!=l) std::memset(r,0,sizeof(float)*static_cast<size_t>(n));
    if(!ctx->events||ctx->num_events==0){ dk_render(&inst->st,l,r,0,n); return SYNAPS_DSP_OK; }
    struct Ev{uint32_t off,ord; synaps_dsp_event_t e;};
    const uint32_t cnt=std::min<uint32_t>(ctx->num_events,256u); Ev arr[256];
    for(uint32_t i=0;i<cnt;++i) arr[i]={std::min(ctx->events[i].sample_offset,ctx->num_frames),i,ctx->events[i]};
    std::sort(arr,arr+cnt,[](const Ev&a,const Ev&b){return a.off!=b.off?a.off<b.off:a.ord<b.ord;});
    uint32_t cur=0;
    for(uint32_t i=0;i<cnt;++i){
        if(arr[i].off>cur){ dk_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(arr[i].off-cur)); cur=arr[i].off; }
        const auto& ev=arr[i].e;
        if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){
            float vel=ev.value>0.0f?ev.value:(ev.data2>0?ev.data2/127.0f:0.85f);
            dk_trigger(&inst->st,vel,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,false);
        } else if(ev.type==SYNAPS_DSP_EVENT_NOTE_OFF){ inst->st.gate_active=0; }
        else if(ev.type==SYNAPS_DSP_EVENT_GATE){
            float g=ev.value!=0.0f?ev.value:static_cast<float>(ev.data2);
            if(g>0.05f) dk_trigger(&inst->st,g,ev.data1>0?midi_to_hz(ev.data1):inst->st.base_hz,true);
            else inst->st.gate_active=0;
        } else if(ev.type==SYNAPS_DSP_EVENT_PITCH_CV){ inst->params[0]=clampf(ev.value,0.0f,1.0f); dk_set_key(&inst->st,"pitch",inst->params[0]); }
        else if(ev.type==SYNAPS_DSP_EVENT_CC&&ev.data1>=0&&static_cast<uint32_t>(ev.data1)<DK_PARAM_COUNT){
            uint32_t s=static_cast<uint32_t>(ev.data1); inst->params[s]=clampf(ev.value,0.0f,1.0f); dk_set_key(&inst->st,kParams[s].id,inst->params[s]);
        }
    }
    if(cur<ctx->num_frames) dk_render(&inst->st,l,r,static_cast<int>(cur),static_cast<int>(ctx->num_frames-cur));
    return SYNAPS_DSP_OK;
}
SYNAPS_DSP_EXPORT const synaps_dsp_api_t* synaps_dsp_get_api(void){
    static const synaps_dsp_api_t api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,&w5_create,&w5_destroy,&w5_reset,&w5_set_sr,&w5_get_io,&w5_pcount,&w5_pinfo,&w5_set_param,&w5_get_param,&w5_process};
    return &api;
}
}
