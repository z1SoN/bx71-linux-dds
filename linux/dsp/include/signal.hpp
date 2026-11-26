#pragma once
#include "fw.hpp"

struct GainCurve {
    Wave x, y;
    explicit GainCurve(const J &table);
    double gain(double frequency) const;
};
void path_eq(Wave &left, Wave &right, int rate, const J &settings);
void path_filters(Wave &samples, int rate, const J &cfg, bool right);
Wave rate_convert(const Wave &samples, int source, int target);
Wave pilot_generate(const Wave &chirp, int rate, const J &options);
inline int checked_rate(int rate) {
    if (rate < 1000 || rate > 768000) throw std::invalid_argument("Invalid sample rate");
    return rate;
}
inline double peak_gain(double db) { return std::pow(10.0, db / 20.0); }
