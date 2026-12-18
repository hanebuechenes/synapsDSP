#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_NOTE = 0, P_MORPH, P_VOICES, P_RES, P_DECAY, P_LEVEL };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"root_midi","Root MIDI","midi","pitch",24.0f,72.0f,48.0f,1.0f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {1,"morph","Morph","norm","formant",0.0f,1.0f,0.45f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {2,"voices","Voices","norm","osc",0.0f,1.0f,0.75f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {3,"resonator","Resonator","norm","formant",0.1f,1.0f,0.62f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {4,"decay_s","Decay S","s","env",0.2f,10.0f,3.2f,0.1f,SYNAPS_DSP_CURVE_EXP,SYNAPS_DSP_PARAM_NONE},
    {5,"level","Level","norm","out",0.0f,1.0f,0.62f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024;
    float p[kParamCount]={48.0f,0.45f,0.75f,0.62f,3.2f,0.62f};
    double ph[4]={0}; float env=1.0f, dc_xl=0, dc_yl=0, dc_xr=0, dc_yr=0;
    synaps_dsp::SvFilter f1{}, f2{};
};
static synaps_dsp_status_t f_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void f_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t f_reset(synaps_dsp_instance_t* i,uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    for(int v=0;v<4;++v) x->ph[v]=static_cast<double>((seed+v*97ULL)%1000ULL)/1000.0;
    x->env=1.0f; x->f1.reset(); x->f2.reset(); x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t f_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void f_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t f_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t f_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t f_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float f_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t f_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    static constexpr double kSemi[4]={0.0,3.0,7.0,10.0};
    float note=x->p[P_NOTE];
    const double env_d=std::exp(-1.0/(std::max(0.1f,x->p[P_DECAY])*sr));
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    uint32_t evi=0;
    for(uint32_t n=0;n<c->num_frames;++n){
        while(evi<c->num_events&&c->events[evi].sample_offset<=n){
            const auto& ev=c->events[evi++];
            if(ev.type==SYNAPS_DSP_EVENT_NOTE_ON){note=static_cast<float>(ev.data1); x->env=1.0f;}
            else if(ev.type==SYNAPS_DSP_EVENT_GATE&&ev.value>0.5f){x->env=1.0f;}
        }
        const float mm=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const float m=std::clamp(x->p[P_MORPH]+mm*0.35f,0.0f,1.0f);
        const double root=440.0*std::pow(2.0,(note-69.0)/12.0);
        double src=0.0;
        for(int v=0;v<4;++v){
            const double f=root*std::pow(2.0,kSemi[v]/12.0)*(1.0+(v-1.5)*0.004*x->p[P_VOICES]);
            const double dt=f/sr;
            x->ph[v]+=dt; if(x->ph[v]>=1.0) x->ph[v]-=1.0;
            src+=(2.0*x->ph[v]-1.0-synaps_dsp::polyblep(x->ph[v],dt))*0.25;
        }
        const double f1_hz=280.0+m*580.0, f2_hz=820.0+m*1750.0;
        const double q=2.5+x->p[P_RES]*8.5;
        double lp1=0,bp1=0,hp1=0, lp2=0,bp2=0,hp2=0;
        x->f1.step(src,f1_hz,q,sr,lp1,bp1,hp1);
        x->f2.step(src,f2_hz,q,sr,lp2,bp2,hp2);
        x->env=static_cast<float>(x->env*env_d);
        const float l=static_cast<float>((bp1*0.65+bp2*0.45+lp1*0.2)*x->env);
        const float r=static_cast<float>((bp1*0.45+bp2*0.65+lp1*0.2)*x->env);
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl*x->p[P_LEVEL],0.92f);
        or_[n]=synaps_dsp::soft_limit(yr*x->p[P_LEVEL],0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,f_create,f_destroy,f_reset,f_set_sr,f_io,f_pcount,f_pinfo,f_pset,f_pget,f_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
