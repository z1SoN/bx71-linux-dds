#pragma once
#include "fw.hpp"
#include "bx71_hw.h"
#include <array>

struct GainCurve {
    Wave x, y;
    explicit GainCurve(const J &table);
    double gain(double frequency) const;
};
void path_eq(Wave &left, Wave &right, int rate, const J &settings);
struct FilterDelay { double z1 = 0, z2 = 0; };
void ac_coupling(Wave &samples, int rate, FilterDelay &state,
                 uint32_t phase_step = 0, uint64_t gap = 0);
struct PathFilterState {
    std::array<FilterDelay, 3> high{};
    std::array<FilterDelay, 4> low{};
    std::array<FilterDelay, 8> weighting{};
};
void path_filters(Wave &samples, int rate, const J &cfg, bool right, PathFilterState *state = nullptr);
Wave rate_convert(const Wave &samples, int source, int target);
Wave pilot_generate(const Wave &chirp, int rate, const J &options);
inline int checked_rate(int rate) {
    if (rate < 1000 || rate > 768000) throw std::invalid_argument("Invalid sample rate");
    return rate;
}
inline double peak_gain(double db) { return std::pow(10.0, db / 20.0); }

// 激励、反卷积外部参考和延长参考必须在同一采样网格上。半点长度向外取整，
// 但淡出区只占末尾完整的间隔。直接用 t > fade 检测会在边界处多加一个点。
struct ChirpSpan {
    int count, tail_start;
    ChirpSpan(int rate, double begin, double end, double fade) {
        const double dt = 1.0 / rate;
        count = int(std::round((end - begin) / dt));
        tail_start = count - int(std::floor((end - fade) / dt));
    }
};
