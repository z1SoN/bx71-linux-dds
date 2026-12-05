#include "signal.hpp"
#include <map>
#include <numeric>

GainCurve::GainCurve(const J &table) {
    if (table.is_null()) return;
    x=wave(table.at("X")); y=wave(table.at("Y"));
    if (x.empty() || x.size()!=y.size()) throw std::invalid_argument("Invalid EQ table dimensions");
    for (size_t i=0;i<x.size();i++)
        if (!(x[i]>0 && std::isfinite(x[i]) && std::isfinite(y[i])) || (i && x[i]<=x[i-1]))
            throw std::invalid_argument("Invalid EQ table");
}
double GainCurve::gain(double f) const {
    if (x.empty()) throw std::invalid_argument("Missing EQ table");
    auto it=std::lower_bound(x.begin(),x.end(),f);
    size_t i=static_cast<size_t>(it-x.begin());
    if (!i) return y.front();
    if (i==x.size()) return y.back();
    if (x[i]==f) return y[i];
    return y[i-1]+std::log(f/x[i-1])/std::log(x[i]/x[i-1])*(y[i]-y[i-1]);
}

using Complex=std::complex<double>;
void fw_fft(std::vector<Complex> &x,bool inverse) {
    size_t n=x.size();
    if (!n || (n&(n-1))) throw std::invalid_argument("Radix-2 FFT length required");
    for (size_t i=1,j=0;i<n;i++) {
        size_t bit=n>>1;
        while (j&bit) {j^=bit; bit>>=1;}
        j^=bit;
        if (i<j) std::swap(x[i],x[j]);
    }
    // 同一级各组使用完全相同的旋转因子。只缓存前 512 个，避免随 FFT 长度分配新表。
    // 更长的级仍每 512 点按绝对相位重置，保留原来的浮点运算次序。
    Complex roots[512];
    for (size_t len=2; len<=n; len*=2) {
        const double angle=(inverse ? 2 : -2)*fw_pi/len;
        const Complex step(std::cos(angle),std::sin(angle));
        const size_t half=len/2, cached=std::min<size_t>(half,512);
        roots[0]=1.0;
        for (size_t k=1; k<cached; ++k) roots[k]=roots[k-1]*step;
        for (size_t i=0; i<n; i+=len) {
            if (!(i&65535)) checkpoint();
            auto butterfly = [&](size_t k, Complex w) {
                const Complex a=x[i+k], b=x[i+k+half]*w;
                x[i+k]=a+b;
                x[i+k+half]=a-b;
            };
            for (size_t k=0; k<cached; ++k) butterfly(k,roots[k]);
            for (size_t offset=cached; offset<half; offset+=512) {
                Complex w=std::polar(1.,angle*offset);
                for (size_t k=offset; k<offset+512; ++k) {
                    butterfly(k,w);
                    w*=step;
                }
            }
        }
    }
    if (inverse) for (auto &v:x) v/=static_cast<double>(n);
}

namespace {
void equalize(Wave &samples,int rate,const J &settings) {
    if (settings.is_null() || !settings.value("Enabled",false)) return;
    GainCurve curve(settings.at("Table"));
    if (curve.x.empty() || std::any_of(curve.y.begin(),curve.y.end(),[](double v){return std::abs(v)>100;}))
        throw std::invalid_argument("Invalid path EQ curve");
    if (std::all_of(curve.y.begin(),curve.y.end(),[&](double v){return v==curve.y.front();})) {
        double gain=peak_gain(curve.y.front());
        for (auto &v:samples) v*=gain;
        return;
    }
    constexpr int taps=2048, size=2*taps;
    std::vector<Complex> spec(size), work(size);
    Wave tail(taps-1);
    for (int i=0;i<size;i++) spec[i]=curve.gain(std::max(1.,std::min(i,size-i)*double(rate)/size))*std::log(10.)/20;
    fw_fft(spec,true);
    for (int i=1;i<taps;i++) spec[i]*=2;
    std::fill(spec.begin()+taps+1,spec.end(),0.);
    fw_fft(spec,false);
    for (auto &v:spec) v=std::exp(v);
    fw_fft(spec,true);
    std::fill(spec.begin()+taps,spec.end(),0.);
    fw_fft(spec,false);
    for (size_t i=0;i<samples.size();i+=taps) {
        size_t count=std::min<size_t>(taps,samples.size()-i);
        std::fill(work.begin(),work.end(),0.); std::copy_n(samples.begin()+i,count,work.begin());
        fw_fft(work,false);
        for (int k=0;k<size;k++) work[k]*=spec[k];
        fw_fft(work,true);
        for (size_t k=0;k<tail.size();k++) work[k]+=tail[k];
        for (size_t k=0;k<count;k++) samples[i+k]=work[k].real();
        for (size_t k=0;k<tail.size();k++) tail[k]=work[k+count].real();
    }
}
}
void path_eq(Wave &left,Wave &right,int rate,const J &settings) {
    if (settings.is_null()) return;
    equalize(left,rate,settings.at("First"));
    equalize(right,rate,settings.at(settings.at("TrackFirst").get<bool>()?"First":"Second"));
}

Wave rate_convert(const Wave &input,int source,int target) {
    checked_rate(source); checked_rate(target);
    if (source==target) return input;
    const double cutoff=std::min(1.,double(target)/source);
    const int radius=int(std::ceil(32/cutoff));
    int phase_count=std::min(4096,target/std::gcd(source,target));
    Wave out(size_t(std::nearbyint(input.size()*double(target)/source)));
    std::map<int,Wave> phases;
    for (size_t i=0;i<out.size();i++) {
        if (!(i&4095)) checkpoint();
        int64_t pos=static_cast<int64_t>(i)*source;
        int phase=int((pos%target)*phase_count/target), start=int(pos/target)-radius+1;
        auto &kernel=phases[phase];
        if (kernel.empty()) {
            kernel.resize(2*radius);
            double sum=0;
            for (int j=0;j<2*radius;j++) {
                double angle=fw_pi*(j-radius+1-double(phase)/phase_count);
                double window=.42+.5*std::cos(angle/radius)+.08*std::cos(2*angle/radius);
                sum+=kernel[j]=window*(std::abs(angle)<1e-12?cutoff:std::sin(angle*cutoff)/angle);
            }
            for (auto &v:kernel) v/=sum;
        }
        double value=0;
        for (int j=std::max(0,-start);j<std::min(2*radius,int(input.size())-start);j++) value+=input[start+j]*kernel[j];
        out[i]=value;
    }
    return out;
}
