#pragma once
#include <cstddef>
#include <cstdint>

namespace bx71 {
// 两路频率用当前记录的周期数表示，角度为第二路减第一路。不可测用 NaN 保留。
struct PairPhase {
    double reference_bin, response_bin, degrees;
};
PairPhase interchannel_phase(const int32_t *paired_q31, size_t count, unsigned reference);
}
