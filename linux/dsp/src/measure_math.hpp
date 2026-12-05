#pragma once
#include "fw.hpp"
#include "bx71_hw.h"
#include <algorithm>
#include <cmath>
#include <complex>
#include <limits>
#include <stdexcept>

namespace sweep_dsp {
using Complex = std::complex<double>;
using Spectrum = std::vector<Complex>;
constexpr double pi = 3.14159265358979323846;
constexpr double tau = 2 * pi;
constexpr double missing_value = std::numeric_limits<double>::quiet_NaN();

inline int power_two(int target) {
    int n = 1;
    while (n < target) n *= 2;
    return n;
}

inline int good_length(int target) {
    constexpr int sizes[] = {1024,1040,1056,1080,1100,1120,1152,1176,1200,1232,
        1280,1296,1344,1372,1400,1440,1500,1512,1536,1568,1600,1620,1664,1728,
        1760,1872,1920,1944,2016};
    for (int scale = 1; ; scale *= 2)
        for (int n : sizes) if (n * scale >= target) return n * scale;
}

inline Spectrum spectrum(const Wave &samples, int n) {
    Spectrum out(n);
    std::copy(samples.begin(), samples.end(), out.begin());
    return out;
}

// 仅显式 Preview 允许在当前工作线程使用单精度。
inline thread_local bx71_hw_t *active_fft=nullptr;
struct FftLease {
    bx71_hw_t *previous;
    explicit FftLease(bx71_hw_t *hw):previous(active_fft) {active_fft=hw;}
    ~FftLease(){active_fft=previous;}
};
inline void radix(Spectrum &v,bool inverse) {
    size_t n=v.size();
    if(!active_fft || n<BX71_HW_MIN_PREVIEW_POINTS) {fw_fft(v,inverse);return;}
    checkpoint();
    if(n>BX71_HW_MAX_PREVIEW_POINTS) {
        const size_t half=n/2;
        Spectrum a(half),b(half);
        for(size_t i=0;i<half;i++){a[i]=v[2*i];b[i]=v[2*i+1];}
        radix(a,inverse);radix(b,inverse);
        const double gain=inverse?.5:1.;
        for(size_t i=0;i<half;i++) {
            auto t=b[i]*std::polar(1.,(inverse?tau:-tau)*i/n);
            v[i]=(a[i]+t)*gain;v[i+half]=(a[i]-t)*gain;
        }
        return;
    }
    // 两个后端均支持原地 FFT，避免为每次内部变换分配第二个复数缓冲。
    std::vector<float> in(2*n);
    for(size_t i=0;i<n;i++){in[2*i]=float(v[i].real());in[2*i+1]=float(v[i].imag());}
    if(bx71_hw_fft_f32(active_fft,in.data(),in.data(),n,inverse))
        throw std::runtime_error(bx71_hw_last_error(active_fft));
    for(size_t i=0;i<n;i++) v[i]={in[2*i],in[2*i+1]};
}

bool mixed_fft(Spectrum &data,bool inverse);

// Bluestein preserves the measurement's actual N-point grid. Only the internal
// convolution uses power-of-two padding.
inline void transform(Spectrum &values, bool inverse = false) {
    int n = static_cast<int>(values.size());
    checkpoint();
    if ((n & (n - 1)) == 0) {
        radix(values, inverse);
        return;
    }
    if (!active_fft && mixed_fft(values,inverse)) return;
    int size = power_two(2 * n - 1);
    Spectrum input(size), kernel(size);
    double sign = inverse ? -1 : 1;
    for (int i = 0; i < n; ++i) {
        Complex chirp = std::polar(1.0, sign * pi * (static_cast<long long>(i) * i % (2LL * n)) / n);
        kernel[i] = chirp;
        if (i > 0) kernel[size - i] = chirp;
        input[i] = values[i] * std::conj(chirp);
        values[i] = std::conj(chirp);
    }
    radix(input, false);
    radix(kernel, false);
    for (int i = 0; i < size; ++i) input[i] *= kernel[i];
    radix(input, true);
    for (int i = 0; i < n; ++i) values[i] *= input[i] / (inverse ? static_cast<double>(n) : 1.);
}

inline double angle(double degrees) {
    if (!std::isfinite(degrees)) return degrees;
    double result = std::fmod(degrees, 360);
    if (result > 180) result -= 360;
    if (result <= -180) result += 360;
    return result;
}

// Chirp PhaseWrap subtracts the nearest turn, with halfway cases away from zero.
inline double chirp_wrapped(double degrees) {
    return degrees - 360. * std::round(degrees / 360.);
}

inline J number(double value) {
    if (std::isnan(value)) return "NaN";
    if (std::isinf(value)) return value > 0 ? "Infinity" : "-Infinity";
    return value;
}

inline double scalar(const J &value) {
    if (value.is_number()) return value.get<double>();
    if (value == "Infinity") return std::numeric_limits<double>::infinity();
    if (value == "-Infinity") return -std::numeric_limits<double>::infinity();
    return missing_value;
}

inline J trace(const Wave &x, const Wave &y) { return J{{"X", packed(x)}, {"Y", packed(y)}}; }

inline const J &field(const J &json, const char *key, const J &fallback) {
    auto it = json.find(key);
    return it == json.end() ? fallback : *it;
}

inline double interpolate_log(const Wave &x, const Wave &y, double hz) {
    if (x.empty()) return missing_value;
    if (hz <= x.front()) return y.front();
    if (hz >= x.back()) return y.back();
    auto index = std::lower_bound(x.begin(), x.end(), hz) - x.begin();
    if (hz == x[index]) return y[index];
    double weight = std::log(hz / x[index - 1]) / std::log(x[index] / x[index - 1]);
    return y[index - 1] + (y[index] - y[index - 1]) * weight;
}

inline double calibration(const J &config) {
    return 20 * std::log10(std::max(1e-6, config.value("InputFullScaleVoltageVrms", 2.0))
        / std::max(1e-6, config.value("OutputFullScaleVoltageVrms", 2.0)));
}

inline double equiripple(double c) {
    return 0.06372625603133489 + c * (0.23940452419651895 + c * (0.35000203221155923 +
        c * (0.24817008904762164 + c * (0.08582735035413477 +
        c * (0.01242535720360149 + c * 0.0004443909552289012)))));
}

inline Wave impulse_window(int count, int peak) {
    int left = std::clamp(static_cast<int>(std::floor(peak * .90)), 0, count);
    int right = std::clamp(static_cast<int>(std::floor((count - peak) * .95)), 0, count - left);
    Wave values(count, 1);
    for (int i = 0; i < left; ++i)
        values[i] = equiripple(std::cos(i * (pi / left) - pi));
    for (int i = 0; i < right; ++i)
        values[count - right + i] = equiripple(std::cos(i * (pi * (1 - 2.0 / right) / right)));
    return values;
}

// AP 的全分辨率图包含覆盖请求区间的完整 FFT 频格。以 20 Hz 为下限时，
// 若间距为 4.87013 Hz，第一点在第 4 格，不能把它移动到 20 Hz 后再插值。
inline Wave covering_grid(double start, double stop, int length, int rate) {
    const int first = std::max(1, int(std::floor(start * length / rate)));
    const int last = std::min(length/2-1, int(std::ceil(stop * length / rate)));
    Wave values;
    for (int k=first; k<=last; ++k) values.push_back(k * (double(rate)/length));
    return values;
}

inline Wave grid(double start, double stop, double bin) {
    int first = static_cast<int>(std::floor(start / bin)) + 1;
    int last = static_cast<int>(std::ceil(stop / bin)) - 1;
    Wave result{start};
    for (int i = first; i <= last; ++i) result.push_back(i * bin);
    result.push_back(stop);
    return result;
}

inline Wave log_grid(double start, double stop, int count) {
    Wave result(count);
    double ratio = std::pow(stop / start, 1 / (count - 1.0));
    for (int i = 0; i < count; ++i)
        result[i] = start * static_cast<double>(std::pow(static_cast<long double>(ratio), static_cast<long double>(i)));
    result.back() = stop;
    return result;
}

inline J point(double hz, double level, double gain, double relative, double phase, double excitation, bool valid) {
    return {{"FrequencyHz", hz}, {"XValue", hz}, {"Ch1LevelDbfs", number(level)},
        {"Ch2LevelDbfs", number(level)}, {"Ch1GainDb", number(gain)}, {"Ch2GainDb", number(gain)},
        {"Ch1RelativeDb", number(relative)}, {"Ch2RelativeDb", number(relative)},
        {"Ch1PhaseDeg", number(phase)}, {"Ch2PhaseDeg", number(phase)}, {"MeasuredPhaseDeg", number(phase)},
        {"Ch1ThdNPercent", "NaN"}, {"Ch1ThdNDb", "NaN"}, {"ActualGeneratorLevelDbfs", "NaN"},
        {"Ch2ThdNPercent", "NaN"}, {"Ch2ThdNDb", "NaN"}, {"ExcitationToneDbfs", number(excitation)},
        {"IsValid", valid}};
}
}
