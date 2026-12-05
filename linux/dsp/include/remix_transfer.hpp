#pragma once
#include "fw.hpp"
#include "bx71_hw.h"
#include "rf_progress.hpp"

namespace bx71 {
J remix_transfer(bx71_hw_t *hw, const J &request, double start, double stop, int points, uint32_t route,
                 const RfProgress &progress = {}, J *peer = nullptr);
// Q31 录音按 X、Y 交错，复用无损的双路分析入口。
J remix_transfer_q31(bx71_hw_t *hw, const std::vector<int32_t> &xy, double rate,
                    double start, double stop, int points, const std::string &estimator, bool include_raw = false);
}
