#include "signal.hpp"
namespace {
struct Biquad { double b0,b1,b2,a1,a2; };
struct WeightBank { int rate,kind; double gain; int count; bool apx; Biquad sections[8]; };
#include "weight_bank.inc"
using C=std::complex<double>;

void cascade(Wave &wave,const Biquad *b,int count,double gain,bool apx) {
    for (int s=0;s<count;s++) {
        double z1=0,z2=0;
        for (size_t i=0;i<wave.size();i++) {
            if ((i&65535)==0) checkpoint();
            double x=wave[i]*(s?1:gain);
            double y=(apx?x:b[s].b0*x)+z1;
            z1=apx?-b[s].a1*y+z2+b[s].b1*x:b[s].b1*x-b[s].a1*y+z2;
            z2=apx?-b[s].a2*y+b[s].b2*x:b[s].b2*x-b[s].a2*y;
            wave[i]=y;
        }
    }
}
void butterworth(Wave &wave,int rate,double f,bool high) {
    int order=high?4:8;
    double k=std::tan(fw_pi*std::clamp(f,1.,rate*.495)/rate), kk=k*k;
    Biquad stages[4];
    for (int s=0;s<order/2;s++) {
        double iq=2*std::cos((2*s+1)*fw_pi/(2*order)), norm=1/(1+iq*k+kk);
        double b=high?norm:kk*norm;
        stages[s]={b,(high?-2:2)*b,b,2*(kk-1)*norm,(1-iq*k+kk)*norm};
    }
    cascade(wave,stages,order/2,1,false);
}
void elliptic(Wave &wave,int rate,double f,bool high) {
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
    cascade(wave,b,high?3:4,(high?1.00057581198936:.99942451938)/factor,true);
}
}
void path_filters(Wave &samples,int rate,const J &cfg,bool right) {
    const std::string prefix=right?"Ch2":"Ch1";
    double hp=cfg.at("HighPassHz"), lp=cfg.at("LowPassHz");
    if (cfg.at(prefix+"HighPassEnabled").get<bool>() && hp>0) {
        if (cfg.at("HighPassType")==0 && std::abs(hp-10)<.05) {
            double v=std::asinh(1/std::sqrt(std::pow(10.,.002/10)-1))/2;
            C pole=std::exp((2*fw_pi*20/rate)/(C(-std::sinh(v),std::cosh(v))/std::sqrt(2.)));
            Biquad b={1,-2,1,-2*pole.real(),std::norm(pole)};
            double d=1-b.a1+b.a2;
            cascade(samples,&b,1,1/std::sqrt(16/(d*d)),true);
        } else if (cfg.at("HighPassType")==1) elliptic(samples,rate,hp,true);
        else butterworth(samples,rate,hp,true);
    }
    if (cfg.at(prefix+"LowPassEnabled").get<bool>() && lp>0) {
        if (cfg.at("LowPassType")!=0) elliptic(samples,rate,lp,false);
        else butterworth(samples,rate,lp,false);
    }
    int kind=cfg.at("Weighting");
    if (kind && cfg.at(prefix+"WeightingEnabled").get<bool>()) {
        for (const auto &weight: weights) if (weight.rate==rate && weight.kind==kind) {
            cascade(samples,weight.sections,weight.count,weight.gain,weight.apx);
            return;
        }
        throw std::invalid_argument("No weighting coefficients for this sample rate");
    }
}
