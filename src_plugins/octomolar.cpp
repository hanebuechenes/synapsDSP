#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_NOTE = 0, P_DETUNE, P_SUB, P_CUTOFF, P_DECAY, P_LEVEL };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"chord_semis","Chord MIDI","midi","pitch",24.0f,84.0f,48.0f,1.0f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {1,"detune","Detune","norm","osc",0.0f,1.0f,0.22f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {2,"sub_mix","Sub Mix","norm","sub",0.0f,1.0f,0.35f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {3,"cutoff","Cutoff","norm","filter",0.05f,1.0f,0.45f,0.01f,SYNAPS_DSP_CURVE_EXP,SYNAPS_DSP_PARAM_NONE},
    {4,"decay","Decay","s","env",0.1f,8.0f,1.4f,0.05f,SYNAPS_DSP_CURVE_EXP,SYNAPS_DSP_PARAM_NONE},
    {5,"level","Level","norm","out",0.0f,1.0f,0.65f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024;
    float p[kParamCount]={48.0f,0.22f,0.35f,0.45f,1.4f,0.65f};
    double ph[8]={0}, sub_ph=0.0; float env=1.0f, dc_xl=0, dc_yl=0, dc_xr=0, dc_yr=0;
    synaps_dsp::SvFilter svf{};
};
static synaps_dsp_status_t o_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void o_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t o_reset(synaps_dsp_instance_t* i,uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    for(int v=0;v<8;++v) x->ph[v]=static_cast<double>((seed+v*131ULL)%1000ULL)/1000.0;
    x->sub_ph=0.0; x->env=1.0f; x->svf.reset(); x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t o_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void o_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t o_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t o_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t o_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float o_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t o_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    static constexpr double kSemi[8]={0,3,7,10,12,14,19,24};
    float note=x->p[P_NOTE];
    const double env_d=std::exp(-1.0/(std::max(0.05f,x->p[P_DECAY])*sr));
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    uint32_t evi=0;
    for(uint32_t n=0;n<c->num_frames;++n){
        while(evi<c->num_events&&c->events[evi].sample_offset<=n){
            const auto& ev=c->events[evi++];
            if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){note=static_cast<float>(ev.data1); x->env=1.0f;}
            else if(ev.type==SYNAPS_DSP_EVENT_GATE&&ev.value>0.5f){x->env=1.0f;}
        }
        const float mc=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const double root=440.0*std::pow(2.0,(note-69.0)/12.0);
        const double lp_hz=120.0+5200.0*std::clamp(x->p[P_CUTOFF]+mc*0.35f,0.05f,1.0f);
        double sl=0,sr_=0;
        for(int v=0;v<8;++v){
            const double det=(v-3.5)*x->p[P_DETUNE]*0.12;
            const double f=root*std::pow(2.0,(kSemi[v]+det)/12.0);
            const double dt=f/sr;
            x->ph[v]+=dt; if(x->ph[v]>=1.0) x->ph[v]-=1.0;
            const double saw=2.0*x->ph[v]-1.0-synaps_dsp::polyblep(x->ph[v],dt);
            const double pan=v/7.0;
            sl+=saw*(1.0-0.5*pan); sr_+=saw*(0.5+0.5*pan);
        }
        x->sub_ph+=(root*0.5)/sr; if(x->sub_ph>=1.0) x->sub_ph-=1.0;
        const double sub=std::sin(2.0*synaps_dsp::kPi*x->sub_ph)*x->p[P_SUB]*1.4;
        double lp=0,bp=0,hp=0;
        x->svf.step((sl+sr_)*0.125+sub*0.35,lp_hz,1.6,sr,lp,bp,hp);
        x->env=static_cast<float>(x->env*env_d);
        const float l=static_cast<float>((sl*0.14+lp*0.55)*x->env);
        const float r=static_cast<float>((sr_*0.14+lp*0.55)*x->env);
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl*x->p[P_LEVEL],0.90f);
        or_[n]=synaps_dsp::soft_limit(yr*x->p[P_LEVEL],0.90f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,o_create,o_destroy,o_reset,o_set_sr,o_io,o_pcount,o_pinfo,o_pset,o_pget,o_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
