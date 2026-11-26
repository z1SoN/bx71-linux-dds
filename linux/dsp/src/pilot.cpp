#include "signal.hpp"
#include <array>
#include <cstdio>
#include <numeric>

namespace {
using C=std::complex<double>;
struct Pilot {int end=0; double hz=0,level=0;};
void validate(const J &o,int rate) {
    double f=o.at("Frequency"),ms=o.at("DurationMs"),gap=o.at("SilenceMs"),extra=o.at("AdditionalSilenceMs");
    if (!(f>=200 && f<=.4*rate && ms>=100000/f && ms<=5000 && gap>=10 && gap<=5000 && extra>=0 && extra<=5000 &&
          o.at("Iterations")>=1 && o.at("Iterations")<=1000 && o.at("LevelDbfs")>=-120 && o.at("LevelDbfs")<=0 &&
          o.at("ThresholdDbfs")>=-140 && o.at("ThresholdDbfs")<=0 && o.at("TimeoutSeconds")>0 && o.at("TimeoutSeconds")<=600))
        throw std::invalid_argument("Invalid pilot settings");
}
void bandpass(Wave &x,double center,int rate) {
    double w=std::tan(fw_pi*center/rate),w1=std::tan(fw_pi*(center*2/3)/rate),bw=w*w/w1-w1;
    C bp(-.5*bw,.5*std::sqrt(3.)*bw),disc=std::sqrt(bp*bp-4*w*w);
    C roots[]={.5*(bp+disc),.5*(bp-disc)};
    struct Section {double b,a1,a2;};
    Section sections[3]; double gain=1;
    C z=std::polar(1.,-2*fw_pi*center/rate);
    for (int i=0;i<3;i++) {
        double c1=i?-2*roots[i-1].real():bw,c0=i?std::norm(roots[i-1]):w*w,d=1+c1+c0;
        auto &s=sections[i]; s={bw/d,2*(c0-1)/d,(1-c1+c0)/d};
        gain/=std::abs(s.b*(1.-z*z)/(1.+s.a1*z+s.a2*z*z));
    }
    for (const auto &s:sections) {
        double a=0,b=0;
        for (auto &sample:x) {
            double input=sample*gain, y=s.b*input+a;
            a=b-s.a1*y; b=-s.b*input-s.a2*y; sample=y;
        }
        gain=1;
    }
}
Pilot locate(const Wave &signal,int from,int rate,const J &o,double db) {
    validate(o,rate);
    const double f=o.at("Frequency"),ms=o.at("DurationMs");
    const double low=f*.97,high=f*1.03,threshold=peak_gain(db);
    from=std::max(0,from);
    if (size_t(from)>=signal.size()) return {};
    int count=std::min(int(signal.size())-from,int(std::ceil((o.at("TimeoutSeconds").get<double>()+ms/1000)*rate)));
    if (count<64) return {};
    Wave filtered(signal.begin()+from,signal.begin()+from+count);
    double mean=std::accumulate(filtered.begin(),filtered.end(),0.)/count;
    for (auto &v:filtered) v-=mean;
    bandpass(filtered,std::sqrt(low*high),rate);
    int start=0;
    while (start<count && std::abs(filtered[start])<threshold) start++;
    int skip=int(std::ceil(15.*rate/low)), origin=start+skip;
    if (origin>=count) return {};
    int timeout=int(std::ceil(2.*rate/low));
    int length=std::min(count-origin,int(std::ceil(std::round(rate*ms/1000)*1.10))-skip+timeout);
    if (length<16) return {};
    double maximum=0,first=0,previous=1,neg=0,pos=0,dynamic=threshold*.65*std::sin(fw_pi/2*(1-2*high/rate));
    double hyst=.65*std::sin(fw_pi/2*(1-2*high/rate));
    std::array<double,4> last{}; int index=0,cycles=0,end=0,remaining=timeout;
    bool armed=false;
    for (int i=0;i<length;i++) {
        if (!(i&4095)) checkpoint();
        double v=filtered[origin+i]; maximum=std::max(maximum,std::abs(v));
        if (maximum>threshold) dynamic=maximum*hyst;
        if (first!=0 && --remaining<=0) break;
        if (v>=0 && previous<0) {neg=previous;pos=v;index=i;}
        previous=v;
        if (!armed) {if (v < -dynamic) armed=true;}
        else if (v>dynamic) {
            armed=false;
            double a=std::asin(std::clamp(neg/maximum,-1.,1.)),b=std::asin(std::clamp(pos/maximum,-1.,1.));
            double crossing=index-1+(a==b?0:a/(a-b));
            if (first==0) first=crossing;
            else {for (int j=3;j>0;j--) last[j]=last[j-1];last[0]=crossing; end=index-1; cycles++;}
            remaining=timeout;
        }
    }
    cycles-=3;
    if (cycles<std::max(30,int(.55*ms/1000*f)) || maximum<threshold) return {};
    double measured=rate*double(cycles)/(last[3]-first);
    if (!(std::abs(measured/f-1)<=.0301)) return {};
    return {from+origin+end,measured,maximum};
}
double i0(double x) {
    double sum=1,term=1;
    for (int k=1;k<=30;k++) {double a=.5*x/k;term*=a*a;sum+=term;if (term<1e-16*sum) break;}
    return sum;
}
Wave segment(const Wave &x,int start,int count,int tail,double ratio,bool correct,int rate) {
    int needed=int(std::ceil(count/ratio));
    if (start<0 || start>int(x.size()) || needed>int(x.size())-start) throw std::invalid_argument("Pilot found but sweep recording is incomplete");
    int length=std::min(int(x.size())-start,needed+int(std::ceil(tail/ratio)));
    Wave in(x.begin()+start,x.begin()+start+length);
    if (!correct || std::abs(rate/ratio-rate)<1e-9) return in;
    double step=1/ratio, cutoff=.92/std::max(1.,step),norm=i0(13.5);
    Wave out(std::max(1,int(std::nearbyint(length/step))));
    for (size_t i=0;i<out.size();i++) {
        if (!(i&255)) checkpoint();
        double center=i*step,sum=0,value=0;
        for (int k=std::max(0,int(std::ceil(center-48))); k<=std::min(length-1,int(std::floor(center+48)));k++) {
            double d=k-center,u=d/49,w=i0(13.5*std::sqrt(1-u*u))/norm;
            w*=std::abs(d)<1e-12?cutoff:std::sin(fw_pi*cutoff*d)/(fw_pi*d);
            sum+=w;value+=w*in[k];
        }
        out[i]=sum!=0?value/sum:0;
    }
    return out;
}
}
Wave pilot_generate(const Wave &chirp,int rate,const J &o) {
    validate(o,rate);
    int tone=std::lround(rate*o.at("DurationMs").get<double>()/1000),gap=std::lround(rate*o.at("SilenceMs").get<double>()/1000);
    size_t end=tone+gap+chirp.size();
    Wave out(end+size_t(std::ceil(end*.065+rate*(.05+o.at("AdditionalSilenceMs").get<double>()/1000))));
    int taper=std::max(1,int(std::lround(rate*.005))-1);
    double omega=2*fw_pi*o.at("Frequency").get<double>()/rate,amp=peak_gain(o.at("LevelDbfs"));
    for (int i=0;i<tone;i++) {
        double c=i<tone-taper?1:.5+.5*std::cos(fw_pi*(i-tone+taper+1)/taper);
        out[i]=amp*std::sin(i*omega)*c*c;
    }
    std::copy(chirp.begin(),chirp.end(),out.begin()+tone+gap);
    return out;
}

J fw_open_loop(const J &r) {
    int rate=checked_rate(r.at("SampleRate")),input_from=r.at("InputFrom"),ref_from=r.at("ReferenceFrom");
    const J &cfg=r.at("Config"),&o=cfg.at("Pilot");
    Wave l=wave(r.at("Left")),rr=wave(r.at("Right"));
    path_eq(l,rr,rate,r.value("InputEq",J(nullptr)));
    Wave a=wave(r.at("ReferenceLeft")),b=wave(r.at("ReferenceRight"));
    auto active=[](const Wave &w){return std::any_of(w.begin(),w.end(),[](double x){return x!=0;});};
    bool use_a=active(a),use_b=r.at("ReferenceChannels").get<int>()>1 && active(b);
    if (!use_a && !use_b) throw std::invalid_argument("The stimulus WAV has no excitation");
    const Wave &ref=use_a?a:b,&other=use_b?b:a;
    J ls=nullptr,rs=nullptr; char description[120];
    Wave ref1,ref2;
    if (o.at("Enabled").get<bool>()) {
        Pilot trigger=locate(ref,ref_from,rate,o,o.at("LevelDbfs").get<double>()-10);
        if (!trigger.hz) throw std::invalid_argument("Reference pilot not detected");
        double threshold=o.at("ThresholdDbfs"),freq=o.at("Frequency");
        Pilot p=locate(l,input_from,rate,o,threshold),q=r.at("InputChannels")==1?Pilot{}:locate(rr,input_from,rate,o,threshold);
        if (cfg.at("ChirpType")!=2) {
            if (p.hz) ls=100*(p.hz/trigger.hz-1);
            if (q.hz) rs=100*(q.hz/trigger.hz-1);
        }
        std::string ch=o.at("TriggerChannel");
        Pilot chosen=ch=="Ch1"?p:ch=="Ch2"?q:q.level>p.level?q:p;
        if (!chosen.hz) throw std::invalid_argument("Input pilot not detected on trigger channel");
        double ratio=chosen.hz/trigger.hz;
        auto start=[&](Pilot s){return s.end+int(std::nearbyint(rate*(o.at("SilenceMs").get<double>()/1000-.003)*freq/s.hz));};
        int origin=start(trigger),capture=start(chosen);
        int n=int(excitation(cfg,rate,cfg.at("LevelDbfs")).size())+int(std::nearbyint(rate*.007));
        int tail=int(std::nearbyint(rate*std::min(cfg.at("ResponseTailMs").get<double>()/1000,.045+o.at("AdditionalSilenceMs").get<double>()/1000)));
        ref1=segment(ref,origin,n,0,1,false,rate);
        ref2=&ref==&other?ref1:segment(other,origin,n,0,1,false,rate);
        l=segment(l,capture,n,tail,ratio,o.at("CorrectFrequency"),rate);
        rr=r.at("InputChannels")==1?l:segment(rr,capture,n,tail,ratio,o.at("CorrectFrequency"),rate);
        ref_from=origin+n; input_from=capture+int(std::nearbyint(n/ratio));
        std::snprintf(description,sizeof(description),"Open loop #%d · pilot %.2f Hz · shift %.3f%%",r.at("Iteration").get<int>(),chosen.hz,(ratio-1)*100);
    } else {
        ref1=ref;ref2=other;std::snprintf(description,sizeof(description),"Open loop WAV (%d Hz)",rate);
    }
    return {{"ReferenceLeft",packed(ref1)},{"ReferenceRight",packed(ref2)},{"Left",packed(l)},{"Right",packed(rr)},
            {"Source",description},{"ReferenceFrom",ref_from},{"InputFrom",input_from},{"LeftShift",ls},{"RightShift",rs}};
}
