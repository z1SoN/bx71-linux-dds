#pragma once
#include "fw.hpp"
#include "bx71_hw.h"
#include <complex>
#include <optional>

namespace bx71 {

// Cached FFT window weights and split-FFT twiddle factors owned by Engine under dds_mutex_.
struct BenchWindow {
    Wave weights;
    std::vector<std::complex<double>> odd_factor;
    double sum = 0.0;
    double enbw_bins = 0.0;  // 等效噪声带宽，单位为 FFT 格。
    std::string name;

    BenchWindow(size_t n, const std::string &kind);
};

enum class SpectrumMode { Precise, Preview };

struct SpectralPeak {
    double hz, dbfs;
    bool refined;
};

// 输入已完成校准、滤波和加窗。所有模式共用单边频谱的端点和窗增益定标。
Wave linear_spectrum(bx71_hw_t *hw, const Wave &windowed, const BenchWindow &window, SpectrumMode mode);
std::optional<SpectralPeak> spectral_peak(const Wave &bins, const Wave &windowed, double window_sum,
                                          double bin_hz, bool preview, bool refine);
} // namespace bx71
