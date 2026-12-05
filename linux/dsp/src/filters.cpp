#include "signal.hpp"
namespace {
struct Biquad { double b0,b1,b2,a1,a2; };
struct WeightBank { int rate,kind; double gain; int count; bool apx; Biquad sections[8]; };
#include "weight_bank.inc"
using C=std::complex<double>;

void cascade(Wave &wave,const Biquad *b,int count,double gain,bool apx,FilterDelay *state) {
    for (int s=0;s<count;s++) {
        auto [z1,z2] = state[s];
        for (size_t i=0;i<wave.size();i++) {
            if ((i&65535)==0) checkpoint();
            double x=wave[i]*(s?1:gain);
            double y=(apx?x:b[s].b0*x)+z1;
            z1=apx?-b[s].a1*y+z2+b[s].b1*x:b[s].b1*x-b[s].a1*y+z2;
            z2=apx?-b[s].a2*y+b[s].b2*x:b[s].b2*x-b[s].a2*y;
            wave[i]=y;
        }
        state[s] = {z1,z2};
    }
}
void butterworth(Wave &wave,int rate,double f,bool high,FilterDelay *state) {
    int order=high?4:8;
    double k=std::tan(fw_pi*std::clamp(f,1.,rate*.495)/rate), kk=k*k;
    Biquad stages[4];
    for (int s=0;s<order/2;s++) {
        double iq=2*std::cos((2*s+1)*fw_pi/(2*order)), norm=1/(1+iq*k+kk);
        double b=high?norm:kk*norm;
        stages[s]={b,(high?-2:2)*b,b,2*(kk-1)*norm,(1-iq*k+kk)*norm};
    }
    cascade(wave,stages,order/2,1,false,state);
}
void elliptic(Wave &wave,int rate,double f,bool high,FilterDelay *state) {
    static const C hp[]={{-.21719653110351217,1.2113624052523047},{-.6502780720097704,.8155247260643821}};
    static const double hz[]={2.633492586928729,4.161410779614699};
    static const C lp[]={{-.050061961859382879,1.0544010430691861},{-.17959150307597616,.98310522840240977},
                         {-.38398300339739067,.77530916216000145},{-.60280069931460323,.31633913385572676}};
    static const double lz[]={1.2937938824069803,1.4437942036807718,1.9850289833081445,5.2959231779150429};
    Biquad b[4];
    double pre=std::tan(fw_pi*.5*std::clamp(2*f/rate,1e-6,.99)), factor=1;
    auto bilinear=[](C r){return (1.+r)/(1.-r);};
    for (int i=0;i<(high?2:4);i++) {
        C p=bilinear(high?pre/hp[i]:pre*lp[i]), z=bilinear(high?pre/C(0,hz[i]):pre*C(0,lz[i]));
        b[i]={1,-2*z.real(),std::norm(z),-2*p.real(),std::norm(p)};
        double sign=high?-1:1;
        factor*=(1+sign*b[i].b1+b[i].b2)/(1+sign*b[i].a1+b[i].a2);
    }
    if (high) {
        double p=bilinear(pre/-.878212056512607).real();
        b[2]={1,-1,0,-p,0}; factor*=2/(1+p);
    }
    cascade(wave,b,high?3:4,(high?1.00057581198936:.99942451938)/factor,true,state);
}
}
void ac_coupling(Wave &samples, int rate, FilterDelay &state,
                 uint32_t phase_step, uint64_t gap) {
    double v=std::asinh(1/std::sqrt(std::pow(10.,.002/10)-1))/2;
    C pole=std::exp((2*fw_pi*20/rate)/(C(-std::sinh(v),std::cosh(v))/std::sqrt(2.)));
    Biquad b={1,-2,1,-2*pole.real(),std::norm(pole)};
    double d=1-b.a1+b.a2;
    const double gain=1/std::sqrt(16/(d*d));
    if (gap && phase_step) {
        // Only the internal sine has a known phase increment between disjoint
        // DMA records. Fit its two quadratures without subtracting any DC.
        // Advance the AC difference equation over the gap, including decay of
        // the *existing* transient. All delivered samples still go through IIR.
        const double turn=2*fw_pi/4294967296.;
        const C step=std::polar(1.,phase_step*turn), z=std::conj(step);
        C ref=1.;
        double cc=0,cs=0,ss=0,xc=0,xs=0;
        for (double x : samples) {
            double c=ref.real(),s=ref.imag();
            cc+=c*c; cs+=c*s; ss+=s*s; xc+=x*c; xs+=x*s;
            ref*=step;
        }
        const double det=cc*ss-cs*cs;
        if (det>1e-6*cc*ss && det>0) {
            const C x=gain*C(xc*ss-xs*cs,xc*cs-xs*cc)/det;
            const C y=x*(1.-z)*(1.-z)/((1.-pole*z)*(1.-std::conj(pole)*z));
            const C z1=y-x, z2=(x-b.a2*y)*z;
            const C back=std::polar(1.,-turn*static_cast<uint32_t>(phase_step*gap));
            double u=state.z1-(z1*back).real(), v2=state.z2-(z2*back).real();
            // A^gap for the real two-pole homogeneous recurrence.
            double angle=std::arg(pole)*gap, radius=std::pow(std::abs(pole),double(gap));
            double alpha=radius*std::sin(angle)/pole.imag();
            double beta=radius*std::cos(angle)-alpha*pole.real();
            state={z1.real()+alpha*(-b.a1*u+v2)+beta*u,
                   z2.real()-alpha*b.a2*u+beta*v2};
        } else state={};
    }
    cascade(samples,&b,1,gain,true,&state);
}
void path_filters(Wave &samples,int rate,const J &cfg,bool right,PathFilterState *state) {
    PathFilterState one_record;
    if (!state) state = &one_record;
    const std::string prefix=right?"Ch2":"Ch1";
    double hp=cfg.at("HighPassHz"), lp=cfg.at("LowPassHz");
    const bool high = cfg.at(prefix+"HighPassEnabled").get<bool>() && hp>0;
    const bool ac = high && cfg.value("ApAcPreset",true) && cfg.at("HighPassType")==0 && std::abs(hp-10)<.05;
    if (ac) ac_coupling(samples,rate,state->high[0]);
    if (cfg.at(prefix+"LowPassEnabled").get<bool>() && lp>0) {
        if (cfg.at("LowPassType")!=0) elliptic(samples,rate,lp,false,state->low.data());
        else butterworth(samples,rate,lp,false,state->low.data());
    }
    if (high && !ac) {
        if (cfg.at("HighPassType")==1) elliptic(samples,rate,hp,true,state->high.data());
        else butterworth(samples,rate,hp,true,state->high.data());
    }
    int kind=cfg.at("Weighting");
    if (kind && cfg.at(prefix+"WeightingEnabled").get<bool>()) {
        for (const auto &weight: weights) if (weight.rate==rate && weight.kind==kind) {
            cascade(samples,weight.sections,weight.count,weight.gain,weight.apx,state->weighting.data());
            return;
        }
        throw std::invalid_argument("No weighting coefficients for this sample rate");
    }
}
