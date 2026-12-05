// 逐点扫频的通道相位。输入是判稳后的同一帧，不能把两次单通道采集拼在一起。
#include "interchannel_phase.hpp"
#include "fabric.hpp"
#include "measure_math.hpp"
#include "remix_rf_steps.hpp"

namespace bx71 {
namespace {
using namespace sweep_dsp;
constexpr int width = 3;

// 三项 Blackman-Harris 的主瓣能量重心有小偏差。校正系数与 Remix 的
// SequenceToneMeasurement.CentroidBias 一致，用 AP 原版 PeakFreqInBins 独立校验。
double centroid_error(double offset)
{
    constexpr double coefficients[] = {
        2.37891457165261e-9, -.00110723343611227, -1.8475185200519e-9, .00166903398253309,
        5.32459150969075e-10, -.00123232314615846, -6.90743575402e-11, .000526878390668708,
        3.88232073778795e-12, -.000106426316883181, -7.6543894418315e-14,
        1.29063839040229e-6, -3.4481791499697e-17};
    const double x = std::clamp(offset, -.5, .5);
    double error = 0;
    for (double c : coefficients) error = error*x + c;
    return error;
}

struct Tone {
    double bin, angle;
    bool noisy;
};

Tone analyze(const Spectrum &packed, bool right, Wave &power)
{
    const int n = static_cast<int>(packed.size());
    const int last = n/2;
    // FFT(X+iY) 的正负频格组合出两路实信号。窗权和 FFT 缩放在相位差中抵消。
    auto component = [&](int k) {
        const auto a = packed[k], b = std::conj(packed[k ? n-k : 0]);
        return right ? (a-b)*Complex(0,-.5) : (a+b)*.5;
    };
    const double dc = component(0).real();
    auto ac = [&](int k) {
        // 三项周期窗只有 0、±1、±2 处的直流泄漏，按各格与零格的比值扣除。
        if (k == 0) return Complex{};
        const double ratio = (k == 1 ? -.25 : k == 2 ? .04 : 0.) / .42;
        return component(k) - dc*ratio;
    };
    for (int k=0; k<=last; ++k) power[k] = std::norm(ac(k));
    if (!(n & 1)) power[last] *= .5;
    const int peak = int(std::max_element(power.begin(),power.end()) - power.begin());
    const int radius = std::min({width, peak, last-peak});
    double mass=0, moment=0;
    for (int k=peak-radius; k<=peak+radius; ++k) {
        mass += power[k];
        moment += k*power[k];
    }
    if (!(mass > 0)) return {NAN,NAN,true};
    const double centroid = moment/mass;
    const double bin = centroid - centroid_error(centroid-peak);
    if (!(bin > 0 && bin < last+1)) return {NAN,NAN,true};
    const int lower = int(bin);
    // 窗中心在 N/2。相对下邻频格偏移 δ 时要消去 πδ 的相移。
    const Complex rotated = ac(lower)*std::polar(1., -pi*(bin-lower));
    // Fs/4 的纯余弦可能恰好没有虚部，仍有确定的 ±90° 相位。仅零向量没有方向。
    const double angle = rotated==Complex{} ? NAN : std::atan2(rotated.real(),-rotated.imag());

    // 在独立功率数组估噪。原版屏蔽两端和前 19 个谐波后，按频率线性加权剩余功率。
    const int center = int(std::nearbyint(bin));
    double fundamental=0;
    for (int k=std::max(0,center-width); k<=std::min(last,center+width); ++k) fundamental+=power[k];
    for (int h=1; h<20; ++h) {
        const int index = int(std::nearbyint(h*bin));
        for (int k=std::max(0,index-width); k<=std::min(last,index+width); ++k) power[k]=0;
    }
    double noise=0;
    for (int k=width; k<=last-width; ++k) noise += power[k]*(double(k)/last);
    return {bin, angle, !(fundamental>0 && noise<=.0625*fundamental)};
}
}

template<class Sample>
static PairPhase worksheet(size_t count, Sample sample)
{
    if (count < 16) throw std::invalid_argument("Invalid phase record");
    sweep_dsp::Spectrum packed(count);
    for (size_t i=0; i<count; ++i) {
        const double t = sweep_dsp::tau*i/count;
        const double w = .42 - .5*std::cos(t) + .08*std::cos(2*t);
        packed[i] = sample(i)*w;
    }
    sweep_dsp::transform(packed);
    Wave power(count/2+1);
    const auto x = analyze(packed,false,power);
    const auto y = analyze(packed,true,power);
    double degrees = NAN;
    if (!y.noisy && std::abs((y.bin-x.bin)/x.bin) < .001) {
        const double turns = (y.angle-x.angle)/sweep_dsp::tau + .5;
        degrees = (turns-std::floor(turns)-.5)*360.;
    }
    return {x.bin,y.bin,degrees};
}

PairPhase interchannel_phase(const int32_t *xy, size_t count, unsigned reference)
{
    if (!xy || (reference!=1 && reference!=2)) throw std::invalid_argument("Expected IN1 or IN2 reference");
    return worksheet(count, [&](size_t i) {
        return sweep_dsp::Complex(from_q31(xy[2*i+reference-1]),from_q31(xy[2*i+2-reference]));
    });
}
}
