#pragma once
#include "fw.hpp"
#include <algorithm>
#include <cmath>

namespace sweep_dsp {

// 输入已经校准，1.0 表示数字满量程。先求直流再累加残差，保住大直流上的单码交流。
struct Levels {
    double mean, rms, ac_power, minimum, maximum;

    double peak() const { return std::max(maximum, -minimum); }
    double peak_to_peak() const { return maximum - minimum; }
};

inline Levels levels(const Wave &samples)
{
    if (samples.empty()) throw std::invalid_argument("Empty measurement record");
    double sum = 0, energy = 0;
    double lo = samples.front(), hi = lo;
    for (double x : samples) {
        sum += x;
        energy += x * x;
        lo = std::min(lo, x);
        hi = std::max(hi, x);
    }
    const double mean = sum / samples.size();
    double ac = 0;
    for (double x : samples) ac += (x - mean) * (x - mean);
    return {mean, std::sqrt(energy / samples.size()), ac / samples.size(), lo, hi};
}

} // namespace sweep_dsp
