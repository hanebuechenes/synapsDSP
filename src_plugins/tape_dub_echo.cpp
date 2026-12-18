#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
#include <vector>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_TIME = 0, P_FB, P_WOW, P_LP, P_DRIVE, P_MIX };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"time_ms","Time MS","ms","delay",20.0f,1400.0f,375.0f,1.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {1,"feedback","Feedback","norm","delay",0.0f,0.94f,0.58f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {2,"wow_depth","Wow Depth","norm","tape",0.0f,1.0f,0.22f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {3,"fb_lp","FB LP Hz","hz","tone",350.0f,8500.0f,2600.0f,10.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {4,"drive","Drive","norm","tape",0.0f,1.0f,0.35f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {5,"mix","Mix","norm","out",0.0f,1.0f,0.55f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024;
    float p[kParamCount]={375.0f,0.58f,0.22f,2600.0f,0.35f,0.55f};
    std::vector<float> dl, dr; size_t w=0; double lfo=0.0;
    float lp_l=0, lp_r=0, dc_xl=0, dc_yl=0, dc_xr=0, dc_yr=0;
    void alloc(){ const size_t n=static_cast<size_t>(sr*2.0)+16; dl.assign(n,0.0f); dr.assign(n,0.0f); w=0; }
};
static synaps_dsp_status_t t_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; x->alloc();
    *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void t_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t t_reset(synaps_dsp_instance_t* i,uint64_t seed){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->lfo=static_cast<double>(seed%1000ULL)/1000.0; x->lp_l=x->lp_r=x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0;
    x->alloc(); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t t_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; x->alloc(); return SYNAPS_DSP_OK;
}
static void t_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=2; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t t_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t t_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t t_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float t_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t t_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float *il=c->audio_in&&c->audio_in[0]?c->audio_in[0]:nullptr;
    const float *ir=c->audio_in&&c->audio_in[1]?c->audio_in[1]:il;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    if(x->dl.size()<16) x->alloc();
    const size_t cap=x->dl.size();
    const float lpa=static_cast<float>(1.0-std::exp(-2.0*synaps_dsp::kPi*x->p[P_LP]/sr));
    const float dca=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    const float drv=1.0f+x->p[P_DRIVE]*3.0f;
    for(uint32_t n=0;n<c->num_frames;++n){
        const float mf=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const float inl=il?il[n]:0.0f, inr=ir?ir[n]:0.0f;
        x->lfo+=0.65/sr; if(x->lfo>=1.0) x->lfo-=1.0;
        const double wow=std::sin(2.0*synaps_dsp::kPi*x->lfo)*x->p[P_WOW]*12.0;
        const double d_ms=std::clamp(static_cast<double>(x->p[P_TIME])*(1.0+mf*0.35)+wow,10.0,1800.0);
        const double ds=std::min(static_cast<double>(cap-2),(d_ms*0.001)*sr);
        const size_t i0=static_cast<size_t>(ds); const float frac=static_cast<float>(ds-i0);
        const size_t r0=(x->w+cap-i0)%cap, r1=(r0+cap-1)%cap;
        const float dl=x->dl[r0]*(1.0f-frac)+x->dl[r1]*frac;
        const float dr=x->dr[r0]*(1.0f-frac)+x->dr[r1]*frac;
        x->lp_l+=lpa*(dl-x->lp_l); x->lp_r+=lpa*(dr-x->lp_r);
        const float wl=synaps_dsp::sat_tanh(inl+x->lp_l*x->p[P_FB],drv);
        const float wr=synaps_dsp::sat_tanh(inr+x->lp_r*x->p[P_FB],drv);
        x->dl[x->w]=std::isfinite(wl)?wl:0.0f; x->dr[x->w]=std::isfinite(wr)?wr:0.0f;
        x->w=(x->w+1)%cap;
        const float mix=x->p[P_MIX];
        const float l=inl*(1.0f-mix)+x->lp_l*mix, r=inr*(1.0f-mix)+x->lp_r*mix;
        const float yl=l-x->dc_xl+dca*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dca*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl,0.92f); or_[n]=synaps_dsp::soft_limit(yr,0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,t_create,t_destroy,t_reset,t_set_sr,t_io,t_pcount,t_pinfo,t_pset,t_pget,t_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
