#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_FREQ = 0, P_DIV, P_TILT, P_DRIFT, P_SAT, P_LEVEL };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"base_hz","Base Hz","hz","sub",28.0f,140.0f,48.0f,0.5f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {1,"div_mix","Sub Mix","norm","sub",0.0f,1.0f,0.72f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {2,"tilt","Tilt","norm","tone",-1.0f,1.0f,-0.45f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {3,"drift","Drift","norm","lfo",0.0f,1.0f,0.35f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {4,"sat","Sat","norm","drive",0.0f,1.0f,0.30f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {5,"level","Level","norm","out",0.0f,1.0f,0.68f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024;
    float p[kParamCount]={48.0f,0.72f,-0.45f,0.35f,0.30f,0.68f};
    double ph1=0.0, ph2=0.0, ph4=0.0, lfo=0.0;
    float lp=0.0f, dc_xl=0.0f, dc_yl=0.0f, dc_xr=0.0f, dc_yr=0.0f;
};
static synaps_dsp_status_t d_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void d_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t d_reset(synaps_dsp_instance_t* i,uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->ph1=x->ph2=x->ph4=0.0; x->lfo=static_cast<double>(seed%1000ULL)/1000.0;
    x->lp=x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0.0f; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t d_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; return SYNAPS_DSP_OK;
}
static void d_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=0; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t d_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t d_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t d_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float d_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t d_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    const float lpa=static_cast<float>(1.0-std::exp(-2.0*synaps_dsp::kPi*260.0/sr));
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    const float drv=1.0f+x->p[P_SAT]*3.5f;
    for(uint32_t n=0;n<c->num_frames;++n){
        const float mf=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        x->lfo+=0.08/sr; if(x->lfo>=1.0) x->lfo-=1.0;
        const double f1=std::clamp(static_cast<double>(x->p[P_FREQ])*(1.0+mf*0.25+std::sin(6.2831853*x->lfo)*x->p[P_DRIFT]*0.04),20.0,220.0);
        x->ph1+=f1/sr; if(x->ph1>=1.0) x->ph1-=1.0;
        x->ph2+=(f1*0.5)/sr; if(x->ph2>=1.0) x->ph2-=1.0;
        x->ph4+=(f1*0.25)/sr; if(x->ph4>=1.0) x->ph4-=1.0;
        const float s1=static_cast<float>(std::sin(6.2831853*x->ph1));
        const float s2=static_cast<float>(std::sin(6.2831853*x->ph2));
        const float s4=static_cast<float>(std::sin(6.2831853*x->ph4));
        const float raw=s1*(1.0f-x->p[P_DIV]*0.4f)+(s2*0.75f+s4*0.65f)*x->p[P_DIV];
        x->lp+=lpa*(raw-x->lp);
        const float tilt=x->p[P_TILT];
        const float mix_sig=tilt<0.0f?(raw*(1.0f+tilt)+x->lp*(-tilt)):(raw*(1.0f-tilt)+(raw-x->lp)*tilt);
        const float sat=synaps_dsp::sat_tanh(mix_sig,drv);
        const float pan=static_cast<float>(std::sin(6.2831853*x->lfo*0.5)*x->p[P_DRIFT]*0.35);
        const float l=sat*(0.5f-0.5f*pan), r=sat*(0.5f+0.5f*pan);
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl*x->p[P_LEVEL],0.92f);
        or_[n]=synaps_dsp::soft_limit(yr*x->p[P_LEVEL],0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,d_create,d_destroy,d_reset,d_set_sr,d_io,d_pcount,d_pinfo,d_pset,d_pget,d_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
