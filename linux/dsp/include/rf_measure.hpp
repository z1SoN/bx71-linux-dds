#pragma once

#include "bx71_hw.h"
#include "rf_progress.hpp"
#include "nlohmann/json.hpp"
#include <functional>
#include <vector>

namespace bx71 {
// Internal digital loopback. Each band publishes its true capture rate.
nlohmann::json measure_rf(bx71_hw_t *hw, const nlohmann::json &request);

// 只在同步回调期间借用采集缓冲。每对包含两个同步 Q31 样本。
// 保留原始位宽，避免验证时把 Q1.31 截成 Q1.15 再与全精度结果比较。
struct RfPcmView {
    const void *data;
    size_t bytes;
    unsigned bits;
    RfPcmView(const std::vector<int32_t> &xy) : data(xy.data()), bytes(xy.size()*sizeof(int32_t)), bits(32) {}
};
using RfObserver = std::function<void(RfPcmView, const nlohmann::json &)>;
nlohmann::json measure_rf_observed(bx71_hw_t *hw, const nlohmann::json &request, const RfObserver &observer,
                                   const RfProgress &progress = {});

}
