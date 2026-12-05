#pragma once
#include "fw.hpp"
#include <algorithm>
#include <cmath>
#include <complex>

namespace bx71 {

// 增益用幅值比。仅仪表读数有 -180 dB 下限，原始 H1、H2 和线性频谱保留原值。
inline double magnitude_db(double ratio)
{
    return 20.0 * std::log10(std::max(ratio, 1e-9));
}

// AP 的步进工作表取 [-180,180)，传递函数取 (-180,180]。扫频脉冲沿用 chirp_wrapped。
inline double phase_degrees(std::complex<double> response)
{
    return std::arg(response) * 180.0 / fw_pi;
}

inline double worksheet_phase_deg(double degrees)
{
    return degrees - 360.0 * std::floor(degrees / 360.0 + .5);
}

inline double unwrap_degrees(double previous, double degrees)
{
    return std::isfinite(previous) ? previous + std::remainder(degrees - previous, 360.0) : degrees;
}

// 正的输入延迟需要补回正相位。幅度校准没有显示门限，未定义的相位由调用方保留。
struct ResponseCorrection {
    double gain_db;
    double delay_ns;

    double phase_deg(double hz) const { return 360.0 * hz * delay_ns * 1e-9; }
};

inline ResponseCorrection response_correction(double gain, double delay, double ref_gain, double ref_delay)
{
    return {20.0 * std::log10(gain / ref_gain), delay - ref_delay};
}

} // namespace bx71
