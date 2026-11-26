#pragma once
#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdint>
#include <stdexcept>
#include <vector>
#include "nlohmann/json.hpp"

using J = nlohmann::json;
using Wave = std::vector<double>;
constexpr double fw_pi = 3.14159265358979323846;
extern "C" int bx71_poll(void);
extern "C" int bx71_multiply(const double *, double *, unsigned);
inline void checkpoint() {
    if (bx71_poll()) throw std::runtime_error("Measurement cancelled");
}
struct FastPlan {
    Wave hz, transition, discard, measure;
    double ending = 0, duration = 0;
};
FastPlan fast_plan(const J &config, int rate);
Wave excitation(const J &config, int rate, double db);
Wave wave(const J &encoded);
J packed(const Wave &samples);
void fw_fft(std::vector<std::complex<double>> &data, bool inverse);
J fw_measure(const J &request);
J fw_present(const J &request);
J fw_prepare(const J &request);
J fw_window(const J &request);
J fw_open_loop(const J &request);
