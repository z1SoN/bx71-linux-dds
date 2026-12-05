#include "bench_spectrum.hpp"
#include "measure_math.hpp"

namespace bx71 {

BenchWindow::BenchWindow(size_t n, const std::string &kind)
    : weights(n), name(kind)
{
    const double step = sweep_dsp::tau / n;
    for (size_t i = 0; i < n; ++i) {
        const double x = step * i;
        if (name == "AP-Equiripple") {
            weights[i] = sweep_dsp::equiripple(std::cos(x - fw_pi));
        } else if (name == "Hann") {
            weights[i] = 0.5 - 0.5 * std::cos(x);
        } else if (name == "Blackman-Harris AP") {
            // APx500 的 BlackmanHarris 为三项周期窗。四项窗另有独立枚举 BlackmanHarris4。
            weights[i] = 0.42 - 0.5 * std::cos(x) + 0.08 * std::cos(2.0 * x);
        } else if (name == "Blackman-Harris") {
            weights[i] = 0.35875 - 0.48829 * std::cos(x) + 0.14128 * std::cos(2.0 * x) -
                         0.01168 * std::cos(3.0 * x);
        } else if (name == "Flat Top") {
            // APx500 10.0.0.17 FlatTop 以窗心为零相位。用原版 GenerateWindow 全窗校验，
            // 同名的通用五项平顶窗会改变相邻频格的幅度。
            const double c = std::cos(x - fw_pi);
            weights[i] = -0.05828331947022 + c * (0.15550277475633 + c * (0.49819630174675 +
                         c * (0.34465939386184 + c * 0.05990373024506)));
        } else if (name == "Rectangular") {
            weights[i] = 1.0;
        } else {
            throw std::invalid_argument("Unknown Bench FFT window");
        }
        sum += weights[i];
        enbw_bins += weights[i] * weights[i];
    }
    // 一个窗只计算一次。显示功率谱密度时，再用当前采样率换算成 Hz。
    enbw_bins *= n / (sum * sum);

    if (n > BX71_HW_MAX_PREVIEW_POINTS) {
        // Pack even and odd real samples into a single N/2 complex FFT.
        // -j * exp(-j 2*pi*k/N) multiplies the antisymmetric part below.
        odd_factor.resize(n / 2 + 1);
        for (size_t k = 0; k < odd_factor.size(); ++k) {
            odd_factor[k] = {-std::sin(step * k), -std::cos(step * k)};
        }
    }
}

Wave linear_spectrum(bx71_hw_t *hw, const Wave &samples, const BenchWindow &window, SpectrumMode mode)
{
    const size_t n = samples.size();
    const bool preview = mode == SpectrumMode::Preview;
    const bool split = preview && n > BX71_HW_MAX_PREVIEW_POINTS;
    const size_t length = split ? n / 2 : n;
    std::vector<float> fft(preview ? 2*length : 0);
    sweep_dsp::Spectrum precise(!preview ? n : 0);
    for (size_t i = 0; i < n; ++i) {
        const double x = samples[i];
        if (preview) fft[split ? i : 2*i]=static_cast<float>(x);
        else precise[i]=x;
    }
    if (!preview) {
        sweep_dsp::transform(precise);
    } else if (bx71_hw_fft_f32(hw, fft.data(), fft.data(), length, 0)) {
        throw std::runtime_error(bx71_hw_last_error(hw));
    }

    auto bin = [&](size_t k) {
        if (!preview) return precise[k];
        return std::complex<double>(fft[2 * k], fft[2 * k + 1]);
    };
    Wave spectrum(n / 2 + 1);
    for (size_t k = 0; k <= n / 2; ++k) {
        auto value = bin(k % length);
        if (split) {
            const auto mirror = std::conj(bin((length - k) % length));
            value = 0.5 * ((value + mirror) + window.odd_factor[k] * (value - mirror));
        }
        // FftToPowerSpectrum halves endpoint power before the digital
        // peak correction, so endpoint amplitude is scaled by sqrt(2).
        const double scale = (k == 0 || k == n / 2) ? std::sqrt(2.0) : 2.0;
        spectrum[k] = std::abs(value) * scale / window.sum;
    }

    return spectrum;
}

std::optional<SpectralPeak> spectral_peak(const Wave &spectrum, const Wave &samples, double window_sum,
                                          double bin_hz, bool preview, bool refine)
{
    const size_t n = samples.size();
    bool refined = false;
    // The first marker in Remix FindSpectrumPeaks is the strongest local
    // maximum at or above 15 Hz. Preserve the measured bins for the trace.
    size_t peak = 0;
    const size_t first = std::max<size_t>(1, static_cast<size_t>(std::ceil(15.0 / bin_hz)));
    for (size_t k = first; k < n / 2; ++k) {
        if (spectrum[k] > (preview ? 1e-9 : 1e-15) && spectrum[k] >= spectrum[k - 1] && spectrum[k] > spectrum[k + 1] &&
            (!peak || spectrum[k] > spectrum[peak])) {
            peak = k;
        }
    }

    if (peak) {
        double delta = 0.0;
        double level = std::log(spectrum[peak]);
        if (peak > 1 && peak + 1 < n / 2) {
            const double left = std::log(std::max(spectrum[peak - 1], 1e-12));
            const double right = std::log(std::max(spectrum[peak + 1], 1e-12));
            const double curvature = left - 2.0 * level + right;
            if (std::abs(curvature) > 1e-12) {
                delta = std::clamp(0.5 * (left - right) / curvature, -0.5, 0.5);
            }
            level -= 0.25 * (left - right) * delta;
        }

        // Keep the measured bins intact. For a single-frame marker, evaluate
        // only its local maximum in FP64. Centered moments give the first
        // and second derivatives of |DFT|^2 without an extra full transform.
        // A single frame cannot refine a multi-frame power average.
        if (refine && peak >= 4 && peak + 4 < n / 2) {
            double f = peak + delta;
            for (unsigned it = 0; it < 3; ++it) {
                const double tau = 6.2831853071795864769;
                const double a = tau * f / n;
                const double c = std::cos(a);
                const double s = std::sin(a);
                double re = 1.0, im = 0.0;
                double sr = 0.0, si = 0.0, tr = 0.0, ti = 0.0, ur = 0.0, ui = 0.0;
                for (size_t j = 0; j < n; ++j) {
                    const double v = samples[j];
                    const double t = double(j) / n - 0.5;
                    const double r = v * re;
                    const double q = v * im;
                    sr += r;
                    si += q;
                    tr += r * t;
                    ti += q * t;
                    ur += r * t * t;
                    ui += q * t * t;
                    const double tmp = re * c - im * s;
                    im = im * c + re * s;
                    re = tmp;
                }
                const double curvature = tr * tr + ti * ti - sr * ur - si * ui;
                const double power = sr * sr + si * si;
                if (!(curvature < -1e-6 * power) || !(power > 0.0)) break;
                const double shift = (sr * ti - si * tr) / (tau * curvature);
                if (std::abs(f - peak) > 0.500001 || std::abs(shift) > 0.25) break;
                level = std::log(2.0 * std::sqrt(power) / window_sum);
                delta = f - peak;
                refined = true;
                if (std::abs(shift) < 1e-8) break;
                f += shift;
            }
        }
        return SpectralPeak{(peak + delta) * bin_hz, 20.0 * level / std::log(10.0), refined};
    }

    return std::nullopt;
}

} // namespace bx71
