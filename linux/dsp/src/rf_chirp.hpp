#pragma once
#include "fw.hpp"
#include <array>

namespace bx71 {
// 射频扫频只返回响应点与冲激响应。帧间不共享缓存，保留以样本计的时间原点。
struct ChirpResponse {
    J points;
    Wave impulse;
    int first = 0, delay = 0;
    double fractional = 0, peak = 0;
};
std::array<ChirpResponse, 2> analyze_chirp_pair(const J &config, int rate, const Wave &reference,
                                                Wave primary, Wave secondary);
}
