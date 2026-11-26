#include "signal.hpp"
#include <cstdlib>
#include <cctype>

namespace {
Wave frequency_table(const J &options, double first, double last) {
    int spacing = options.at("Spacing"), count = options.at("Points");
    if (count < 2 || count > 512) throw std::invalid_argument("Fast Sweep needs 2 to 512 points");
    Wave hz;
    if (spacing == 2) {
        const std::string table = options.at("TableHz");
        const char *p = table.c_str();
        while (*p) {
            if (std::isspace(static_cast<unsigned char>(*p)) || *p == ',' || *p == ';') { ++p; continue; }
            char *end = nullptr;
            double val = std::strtod(p, &end);
            if (p == end || !(val > 0) || hz.size() >= 512) throw std::invalid_argument("Invalid Fast Sweep frequency table");
            hz.push_back(val);
            p = end;
        }
    } else if (spacing >= 3 && spacing <= 6) {
        static const int mantissas[] = {
          100,103,106,109,112,115,118,122,125,128,132,136,140,145,150,155,
          160,165,170,175,180,185,190,195,200,206,212,218,224,230,236,243,
          250,258,265,272,280,290,300,307,315,325,335,345,355,365,375,387,
          400,412,425,437,450,462,475,487,500,515,530,545,560,580,600,615,
          630,650,670,690,710,730,750,775,800,825,850,875,900,925,950,975};
        double low = std::min(first,last), high = std::max(first,last);
        for (int decade = int(std::floor(std::log10(low))); decade <= int(std::floor(std::log10(high))); ++decade)
            for (int k = 0; k < 80; k += 1 << (6-spacing)) {
                double f = mantissas[k] * std::pow(10.0,decade) / 100;
                if (f >= low && f <= high) hz.push_back(f);
            }
        if (last < first) std::reverse(hz.begin(),hz.end());
    } else if (spacing == 0 || spacing == 1) {
        const double ratio = std::pow(last/first, 1.0/(count-1));
        for (int i = 0; i < count; i++)
            hz.push_back(spacing == 1 ? first + (last-first)/(count-1)*i : first*std::pow(ratio,double(i)));
        hz.back() = last;
    } else throw std::invalid_argument("Unknown frequency spacing");
    if (hz.size() < 2 || hz.size() > 512) throw std::invalid_argument("Invalid Fast Sweep point count");
    return hz;
}

Wave fast_signal(const FastPlan &plan, int rate, const Wave &amps) {
    Wave out(static_cast<size_t>(plan.duration * rate + .5));
    size_t cursor = 0;
    double start = 0, phase = 0;
    const double dt = 1.0 / rate;
    auto emit = [&](double time, double from, double to, double a, double b) {
        if (time == 0) return;
        const int count = std::clamp(int((time-(cursor*dt-start))*rate),0,int(out.size()-cursor));
        const double ratio = to/from;
        const double coeff = ratio == 1 ? 0 : 2*fw_pi*from*time/std::log(ratio);
        auto section = [&](double t){return ratio == 1 ? 2*fw_pi*t*from : coeff*(std::pow(ratio,t/time)-1);};
        for (int j=0; j<count; j++) {
            if ((j & 4095) == 0) checkpoint();
            double amp = a;
            if (a != b) {
                double w = (1+std::cos(fw_pi/count*j))*.5;
                if (a < b) amp = b-(b-a)*w*w;
                else { double floor = std::sqrt(b/a), env = floor+(1-floor)*w; amp = a*env*env; }
            }
            out[cursor+j] = amp*std::sin(phase+section((cursor+j)*dt-start));
        }
        cursor += count; start += time; phase += section(time);
    };
    for (size_t i=0; i<amps.size(); ++i) {
        double f = plan.hz[i], amp = amps[i];
        if (!i) emit(plan.transition[0]/2, f,f,0,amp);
        else emit(plan.transition[i],plan.hz[i-1],f,amps[i-1],amp);
        emit(plan.discard[i],f,f,amp,amp);
        emit(plan.measure[i],f,f,amp,amp);
    }
    emit(plan.transition[0]/2+plan.ending,plan.hz.back(),plan.hz.back(),amps.back(),0);
    return out;
}
}

FastPlan fast_plan(const J &cfg, int rate) {
    checked_rate(rate);
    const J &o = cfg.at("FastSweep");
    const double first = cfg.at("StartFrequencyHz"), last = cfg.at("StopFrequencyHz");
    if (!(first > 0 && last > 0)) throw std::invalid_argument("Invalid Fast Sweep frequency range");
    FastPlan p;
    p.hz = frequency_table(o,first,last);
    const double tc=o.at("TransitionCycles"), dc=o.at("DiscardCycles"), mc=o.at("MeasureCycles");
    const double ts=o.at("TransitionMs"), ds=o.at("DiscardMs"), ms=o.at("MeasureMs");
    if (std::min({tc,dc,mc,ts,ds,ms})<0) throw std::invalid_argument("Negative Fast Sweep time");
    double periods=0;
    for (double f:p.hz) {
        if (!(f>0 && f<=rate*.47)) throw std::invalid_argument("Fast Sweep frequency outside passband");
        p.transition.push_back(std::max(ts/1000,tc/f)); p.discard.push_back(std::max(ds/1000,dc/f));
        p.measure.push_back(std::max(ms/1000,mc/f));
        periods+=1/f; p.duration+=p.measure.back()+p.transition.back()+p.discard.back();
    }
    p.ending=p.hz.front()>p.hz.back() && p.transition.front()>0 ? 1/p.hz.back() : 0;
    p.duration+=p.ending;
    const double requested=o.at("AutoTime").get<bool>()?0:cfg.at("DurationSeconds").get<double>();
    if (requested>p.duration) {
        if (!(mc>0)) throw std::invalid_argument("Positive measurement cycles required");
        const double cycles=(requested-p.duration)/periods, d=dc/mc, t=tc/mc;
        p.duration=0;
        for (size_t i=0;i<p.hz.size();i++) {
            double extra=cycles/p.hz[i]; p.measure[i]+=extra*(1-d-t);
            p.transition[i]+=extra*t; p.discard[i]+=extra*d;
            p.duration+=p.measure[i]+p.transition[i]+p.discard[i];
        }
        p.duration+=p.ending;
    }
    if (!(p.duration>0 && p.duration<=15) || *std::min_element(p.measure.begin(),p.measure.end())*rate<1)
        throw std::invalid_argument("Unmeasurable Fast Sweep duration");
    return p;
}

Wave excitation(const J &cfg,int rate,double db) {
    checked_rate(rate);
    const J &channels=cfg.at("Channels");
    int mode=channels.at("EqMode"), kind=cfg.at("ChirpType");
    GainCurve curve(mode?channels.at("EqTable"):J(nullptr));
    auto amp=[&](double f){return peak_gain((mode==2?0:db)+(mode?curve.gain(f):0));};
    if (kind==2) {
        auto p=fast_plan(cfg,rate); Wave amps;
        for (double f:p.hz) amps.push_back(amp(f));
        return fast_signal(p,rate,amps);
    }
    if (kind!=0 && kind!=1) throw std::invalid_argument("Unknown chirp type");
    double first=std::clamp(cfg.at("StartFrequencyHz").get<double>(),5.,rate*.4);
    double stop=cfg.at("StopFrequencyHz");
    if (!(stop>0 && stop<=rate*.47)) throw std::invalid_argument("Stop frequency outside passband");
    stop=std::max(stop,first+10);
    double duration=std::clamp(cfg.at("DurationSeconds").get<double>(),.1,15.);
    double begin=kind==0?-std::min(.05,duration*.1):0;
    const double last=kind==0?std::min(rate*.49,stop*1.05):std::min(rate*.5,stop*1.1);
    double ratio=last/first,l=duration/std::log(ratio),factor=2*fw_pi*first*l;
    const double t2=l*std::log(stop/first), dt=1.0/rate;
    const int n=kind==0?int(std::round((duration-begin)/dt)):std::max(2048,int(std::nearbyint(duration*rate)));
    double base=std::pow(ratio,1/duration), phase0=2*fw_pi*(first*l*(1-std::pow(ratio,begin/duration)));
    double hz=first*std::exp(begin/l), step=std::exp(dt/l), level=amp(first);
    Wave out(n);
    for (int i=0;i<n;i++,hz*=step) {
        if (!(i&4095)) checkpoint();
        double time=kind==0?begin+i*dt:double(i)/rate;
        double phase=kind==0?factor*(std::pow(base,time)-1)+phase0:factor*(std::exp(time/l)-1);
        double env=1;
        if (kind==0 && i<int(std::floor(-begin/dt))) env=.5+.5*std::cos(std::clamp(time*fw_pi/begin,0.,fw_pi));
        else if ((kind==1 && time>t2) || (kind==0 && i>=n-int(std::floor((duration-t2)/dt))))
            env=.5+.5*std::cos(fw_pi*std::clamp((time-t2)/(duration-t2),0.,1.));
        out[i]=(mode?amp(hz):level)*env*env*std::sin(phase);
    }
    return out;
}
