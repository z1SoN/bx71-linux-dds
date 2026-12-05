#pragma once
#include "fw.hpp"
#include "rf_measure.hpp"
#include "rf_bands.hpp"

namespace bx71 {
// One physical sample is one Remix analysis sample. Only the time/frequency
// units change by physical Fs / 48000. There is no PCM resampling.
constexpr int remix_rate = 48000;
// 双响应步进时主返回值给 IN1，second_response 接收同一次记录的 IN2。单响应时留空。
J remix_step(bx71_hw_t *, const RfBand &, double hz, uint32_t route, const J &, const RfObserver &,
             const RfProgress &, J *second_response = nullptr);
}
