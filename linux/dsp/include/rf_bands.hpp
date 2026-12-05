#pragma once

#include "bx71_hw.h"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace bx71 {
struct RfBand {
    double start, stop, rate;
    uint32_t divisor;
};

inline std::vector<RfBand> rf_bands(double start, double stop)
{
    if (!(start >= 0.1 && stop > start && stop <= 25000000.0))
        throw std::invalid_argument("Require 0.1 <= StartHz < StopHz <= 25000000");
    const int count = std::max(1, static_cast<int>(std::ceil(std::log(stop/start) / std::log(32.0))));
    std::vector<RfBand> bands;
    double low = start;
    for (int i = 1; i <= count; ++i) {
        const double high = i == count ? stop : start * std::pow(stop/start, double(i)/count);
        // Allocate at least four samples at the top of the band and a finite
        // count of cycles at its bottom. Publish the exact divided clock.
        const double divisor = std::min(std::ceil(BX71_RF_SAMPLE_RATE_HZ/(512*low)),
                                        std::floor(BX71_RF_SAMPLE_RATE_HZ/(4*high)));
        const auto div = static_cast<uint32_t>(std::max(1.0, divisor));
        bands.push_back({low, high, double(BX71_RF_SAMPLE_RATE_HZ)/div, div});
        low = high;
    }
    return bands;
}
}
