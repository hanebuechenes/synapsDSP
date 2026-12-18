#include "dsp_common.hpp"
#include <algorithm>
#include <cmath>
#include <new>
#include <vector>
namespace {
constexpr uint32_t kParamCount = 6;
enum { P_SIZE = 0, P_DECAY, P_FREEZE, P_DAMP, P_HP, P_MIX };
static const synaps_dsp_param_info_t kParams[kParamCount] = {
    {0,"size","Size","norm","space",0.05f,1.0f,0.65f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {1,"decay_s","Decay S","s","space",0.2f,18.0f,4.5f,0.1f,SYNAPS_DSP_CURVE_EXP,SYNAPS_DSP_PARAM_NONE},
    {2,"freeze","Freeze","norm","space",0.0f,1.0f,0.0f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE},
    {3,"damp_hz","Damp Hz","hz","tone",400.0f,9000.0f,3400.0f,20.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {4,"hp_hz","HP Hz","hz","tone",30.0f,500.0f,140.0f,5.0f,SYNAPS_DSP_CURVE_LOG,SYNAPS_DSP_PARAM_NONE},
    {5,"mix","Mix","norm","out",0.0f,1.0f,0.45f,0.01f,SYNAPS_DSP_CURVE_LINEAR,SYNAPS_DSP_PARAM_NONE}
};
struct Inst {
    double sr=48000.0; uint32_t mb=1024;
    float p[kParamCount]={0.65f,4.5f,0.0f,3400.0f,140.0f,0.45f};
    std::vector<float> buf[4]; size_t pos[4]={0};
    float lp[4]={0}, hp_xl=0, hp_yl=0, hp_xr=0, hp_yr=0, dc_xl=0, dc_yl=0, dc_xr=0, dc_yr=0;
    void alloc(){
        static constexpr float kMs[4]={29.7f,37.1f,41.9f,48.7f};
        for(int k=0;k<4;++k){
            const size_t n=std::max<size_t>(128,static_cast<size_t>(sr*kMs[k]*0.001*2.0)+16);
            buf[k].assign(n,0.0f); pos[k]=0; lp[k]=0.0f;
        }
    }
};
static synaps_dsp_status_t c_create(double sr,uint32_t mb,synaps_dsp_instance_t** out){
    if(!out) return SYNAPS_DSP_ERR_INVALID_ARG; auto* x=new(std::nothrow)Inst(); if(!x) return SYNAPS_DSP_ERR_ALLOC;
    x->sr=sr>1000.0?sr:48000.0; x->mb=mb?mb:1024; x->alloc();
    *out=reinterpret_cast<synaps_dsp_instance_t*>(x); return SYNAPS_DSP_OK;
}
static void c_destroy(synaps_dsp_instance_t* i){delete reinterpret_cast<Inst*>(i);}
static synaps_dsp_status_t c_reset(synaps_dsp_instance_t* i,uint64_t){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->hp_xl=x->hp_yl=x->hp_xr=x->hp_yr=x->dc_xl=x->dc_yl=x->dc_xr=x->dc_yr=0;
    x->alloc(); return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t c_set_sr(synaps_dsp_instance_t* i,double sr,uint32_t mb){
    auto* x=reinterpret_cast<Inst*>(i); if(!x) return SYNAPS_DSP_ERR_INVALID_ARG;
    x->sr=sr>1000.0?sr:48000.0; if(mb) x->mb=mb; x->alloc(); return SYNAPS_DSP_OK;
}
static void c_io(const synaps_dsp_instance_t* i,synaps_dsp_io_spec_t* o){
    if(!o) return; const auto* x=reinterpret_cast<const Inst*>(i);
    o->audio_inputs=2; o->audio_outputs=2; o->mod_inputs=1; o->mod_outputs=0; o->max_block_size=x?x->mb:1024;
}
static uint32_t c_pcount(const synaps_dsp_instance_t*){return kParamCount;}
static synaps_dsp_status_t c_pinfo(const synaps_dsp_instance_t*,uint32_t idx,synaps_dsp_param_info_t* o){
    if(!o||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG; *o=kParams[idx]; return SYNAPS_DSP_OK;
}
static synaps_dsp_status_t c_pset(synaps_dsp_instance_t* i,uint32_t idx,float v){
    auto* x=reinterpret_cast<Inst*>(i); if(!x||idx>=kParamCount) return SYNAPS_DSP_ERR_INVALID_ARG;
    if(!std::isfinite(v)) v=kParams[idx].default_val;
    x->p[idx]=std::clamp(v,kParams[idx].min_val,kParams[idx].max_val); return SYNAPS_DSP_OK;
}
static float c_pget(const synaps_dsp_instance_t* i,uint32_t idx){
    const auto* x=reinterpret_cast<const Inst*>(i); return (x&&idx<kParamCount)?x->p[idx]:0.0f;
}
static synaps_dsp_status_t c_proc(synaps_dsp_instance_t* i,const synaps_dsp_process_ctx_t* c){
    auto* x=reinterpret_cast<Inst*>(i);
    if(!x||!c||!c->audio_out||!c->audio_out[0]||!c->audio_out[1]) return SYNAPS_DSP_ERR_INVALID_ARG;
    const float *il=c->audio_in&&c->audio_in[0]?c->audio_in[0]:nullptr;
    const float *ir=c->audio_in&&c->audio_in[1]?c->audio_in[1]:il;
    float *ol=c->audio_out[0],*or_=c->audio_out[1];
    const double sr=c->sample_rate>1000.0?c->sample_rate:x->sr;
    const float dmp_a=static_cast<float>(1.0-std::exp(-2.0*synaps_dsp::kPi*x->p[P_DAMP]/sr));
    const float hp_a=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*x->p[P_HP]/sr));
    const float dc_a=static_cast<float>(std::exp(-2.0*synaps_dsp::kPi*18.0/sr));
    const bool freeze=x->p[P_FREEZE]>0.5f;
    for(uint32_t n=0;n<c->num_frames;++n){
        const float mf=(c->mod_in&&c->mod_in[0])?c->mod_in[0][n]:0.0f;
        const float sz=std::clamp(x->p[P_SIZE]+mf*0.25f,0.05f,1.0f);
        const float fb=freeze?0.992f:std::clamp(std::pow(0.001f,1.0f/(std::max(0.2f,x->p[P_DECAY])*0.35f)),0.0f,0.97f);
        const float inl=il?il[n]:0.0f, inr=ir?ir[n]:0.0f;
        float tap[4];
        for(int k=0;k<4;++k){
            const size_t cap=x->buf[k].size();
            const size_t d=std::max<size_t>(8,std::min<size_t>(cap-2,static_cast<size_t>((cap-2)*sz*0.5)));
            const size_t rp=(x->pos[k]+cap-d)%cap;
            tap[k]=x->buf[k][rp];
            x->lp[k]+=dmp_a*(tap[k]-x->lp[k]);
        }
        const float sum=(tap[0]+tap[1]+tap[2]+tap[3])*0.5f;
        const float inj=freeze?0.0f:(inl+inr)*0.5f;
        for(int k=0;k<4;++k){
            const float sign=(k%2==0)?1.0f:-1.0f;
            const float w=synaps_dsp::soft_limit(inj+sign*(sum-x->lp[k])*fb,0.95f);
            x->buf[k][x->pos[k]]=w; x->pos[k]=(x->pos[k]+1)%x->buf[k].size();
        }
        float wl=(tap[0]+tap[2])*0.5f, wr=(tap[1]+tap[3])*0.5f;
        const float hpl=wl-x->hp_xl+hp_a*x->hp_yl; x->hp_xl=wl; x->hp_yl=hpl;
        const float hpr=wr-x->hp_xr+hp_a*x->hp_yr; x->hp_xr=wr; x->hp_yr=hpr;
        const float mix=x->p[P_MIX];
        const float l=inl*(1.0f-mix)+hpl*mix, r=inr*(1.0f-mix)+hpr*mix;
        const float yl=l-x->dc_xl+dc_a*x->dc_yl; x->dc_xl=l; x->dc_yl=yl;
        const float yr=r-x->dc_xr+dc_a*x->dc_yr; x->dc_xr=r; x->dc_yr=yr;
        ol[n]=synaps_dsp::soft_limit(yl,0.92f); or_[n]=synaps_dsp::soft_limit(yr,0.92f);
    }
    return SYNAPS_DSP_OK;
}
static const synaps_dsp_api_t g_api={SYNAPS_DSP_ABI_VERSION_MAJOR,SYNAPS_DSP_ABI_VERSION_MINOR,c_create,c_destroy,c_reset,c_set_sr,c_io,c_pcount,c_pinfo,c_pset,c_pget,c_proc};
}
extern "C" const synaps_dsp_api_t* synaps_dsp_get_api(void){return &g_api;}
