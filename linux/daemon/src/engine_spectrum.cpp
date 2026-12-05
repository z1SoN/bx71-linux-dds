/* ============================================================================
 * engine_spectrum.cpp — Bench monitor spectrum, continuous IIR filtering,
 *                       power averaging, and single-frame FP64 peak refinement.
 * ============================================================================ */

#include "bx71_engine_internal.hpp"
#include "../../dsp/src/levels.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <stdexcept>
#include <vector>

namespace bx71 {

namespace detail {

BenchChannel append_bench_spectrum(J &reply, bx71_hw_t *hw, Wave samples, double rate, const J &req,
                           std::unique_ptr<BenchWindow> &cache, const BenchChannel &history,
                           uint64_t source_epoch)
{
    const size_t n = samples.size();
    const auto kind = req.value("Window", std::string("AP-Equiripple"));
    // 精密频谱绝不借道单精度。只有显式选择 Preview 才允许在 FFT 入口舍入到 FP32。
    const auto requested = req.value("Precision", std::string("Precise"));
    const bool compare = requested == "Compare";
    const auto precision = compare ? "Precise" : requested;
    const bool preview = precision == "Preview";
    if (!preview && precision != "Precise") throw std::invalid_argument("Unknown FFT precision");
    if (n < 256 || n > 32768 || (n & (n-1))) throw std::invalid_argument("Invalid spectrum length");
    const auto mode = preview ? SpectrumMode::Preview : SpectrumMode::Precise;
    reply["Precision"] = precision;
    reply["SpectrumBackend"] = preview ? "CPU-FP32" : "CPU-FP64";
    const auto coupling = req.value("Coupling", std::string("DC"));
    const double hp = req.value("HighPassHz", 0.0);
    const double bw = req.value("BandwidthHz", 0.0);
    const double limit = bw > 0.0 ? std::min(bw, rate / 2.0) : rate / 2.0;
    const bool auto_lp = req.value("LowPassAuto", false);
    const double lp = auto_lp ? limit : req.value("LowPassHz", 0.0);
    const J ht = req.value("HighPassType", J(0));
    const J lt = req.value("LowPassType", J(0));

    if (!ht.is_number_integer() || ht < 0 || ht > 1 || !lt.is_number_integer() || lt < 0 || lt > 2) {
        throw std::invalid_argument("Unknown filter type");
    }
    if (lt == 1 && lp != 0.0 && lp != 20000.0 && lp != 40000.0) {
        throw std::invalid_argument("AES17 requires 20 or 40 kHz");
    }
    if (req.contains("BandwidthHz") && (hp >= limit || lp > limit)) {
        throw std::invalid_argument("Filter outside selected bandwidth");
    }

    const J averages = req.value("Averages", J(1));
    if (!averages.is_number_integer() || averages < 1 || averages > 1000) {
        throw std::invalid_argument("Averages must be an integer in [1, 1000]");
    }

    const bool restart = req.value("ResetMonitor", false);
    const bool reset_average = req.value("ResetAveraging", false);
    if (hp < 0.0 || lp < 0.0 || hp >= rate * 0.495 || (lp > 0.0 && hp >= lp)) {
        throw std::invalid_argument("Check HP / LP cutoffs and sample rate");
    }
    if (coupling != "DC" && coupling != "AC" && coupling != "GND") {
        throw std::invalid_argument("Unknown FFT coupling");
    }

    if (!cache || cache->weights.size() != n || cache->name != kind) {
        cache = std::make_unique<BenchWindow>(n, kind);
    }
    const auto &window = *cache;

    // Work on a candidate so a failed FFT never commits half a frame.
    BenchChannel next;
    next.source_epoch = source_epoch;
    next.rate = rate;
    next.coupling = coupling;
    next.hp = hp;
    next.lp = lp >= rate * 0.5 ? 0.0 : std::min(lp, rate * 0.495);
    next.hp_type = hp ? ht.get<int>() : 0;
    next.lp_type = next.lp ? lt.get<int>() : 0;
    next.bandwidth = bw;
    next.window = kind;
    next.precision = precision;
    next.averages = averages.get<unsigned>();

    const bool same_input = !restart && history.source_epoch == source_epoch &&
                            history.rate == rate && history.coupling == coupling;
    next.stream_id = reply.value("StreamId", uint64_t{0});
    const uint64_t start = reply.value("FirstSample", uint64_t{0});
    next.next_sample = start + n;
    const bool contiguous =
        !next.stream_id || (next.stream_id == history.stream_id && start == history.next_sample);
    const bool same_hp = history.hp_type == next.hp_type && history.hp && next.hp;
    const bool same_lp = (history.lp_type != 0) == (next.lp_type != 0) && history.lp && next.lp;

    // APxRT retunes the same HP or elliptic LP in place. Butterworth LP is rebuilt.
    if (same_input && contiguous) {
        next.ac = history.ac;
        if (same_hp) {
            if (std::abs(next.hp - history.hp) <= history.hp * 1e-5) {
                next.hp = history.hp;
            }
            next.filters.high = history.filters.high;
        }
        if (same_lp && (next.lp_type || next.lp == history.lp)) {
            if (next.lp_type && std::abs(next.lp - history.lp) <= history.lp * 1e-5) {
                next.lp = history.lp;
            }
            next.filters.low = history.filters.low;
        }
    }

    const bool same_path = same_input && history.hp == next.hp && history.lp == next.lp &&
                           history.hp_type == next.hp_type && history.lp_type == next.lp_type &&
                           history.bandwidth == bw;
    reply["FilterContinued"] =
        same_input && contiguous &&
        (coupling == "AC" || same_hp || (same_lp && (next.lp_type || next.lp == history.lp)));

    const bool monitor = req.value("MonitorPath", false);
    // 各入口的表头统一使用耦合和滤波后的同一帧。
    auto measure = [&] {
        const auto level = sweep_dsp::levels(samples);
        reply["RmsFs"] = level.rms;
        reply["Meters"] = {{"RmsFs", level.rms}, {"AcRmsFs", std::sqrt(level.ac_power)},
                           {"DcFs", level.mean}, {"MinFs", level.minimum}, {"MaxFs", level.maximum},
                           {"PeakFs", level.peak()}, {"PeakToPeakFs", level.peak_to_peak()},
                           {"CrestDb", level.rms > 0 ? J(20 * std::log10(level.peak() / level.rms)) : J(nullptr)}};
    };

    if (coupling == "AC") {
        const uint32_t step = reply.value("Pinc", 0u) * reply.value("Decimation", 1u);
        const bool advance = !reply.value("External", false) && same_input && next.stream_id &&
                             history.stream_id == next.stream_id && start > history.next_sample &&
                             reply.at("WaveType") == BX71_WAVE_SINE && step > 0 &&
                             step < 0x80000000u && double(step) * n >= 4294967296.0;
        if (advance) {
            next.ac = history.ac;
        }
        ac_coupling(samples, static_cast<int>(rate), next.ac, step,
                    advance ? start - history.next_sample : 0);
        reply["AcGapAdvanced"] = advance;
    } else if (coupling == "GND") {
        std::fill(samples.begin(), samples.end(), 0.0);
    }

    if (next.hp || next.lp) {
        path_filters(samples, static_cast<int>(rate),
                     {{"HighPassHz", next.hp},
                      {"LowPassHz", next.lp},
                      {"HighPassType", next.hp_type},
                      {"LowPassType", next.lp_type},
                      {"ApAcPreset", false},
                      {"Ch1HighPassEnabled", next.hp > 0.0},
                      {"Ch1LowPassEnabled", next.lp > 0.0},
                      {"Weighting", 0}},
                     false, &next.filters);
    }

    measure();
    if (monitor && (reply.contains("NativeQ31") || next.hp || next.lp || coupling != "DC"))
        reply["MonitorFsBase64"] = packed(samples);

    for (size_t i = 0; i < n; ++i) samples[i] *= window.weights[i];
    const double bin_hz = rate / n;
    Wave spectrum = linear_spectrum(hw, samples, window, mode);
    if (compare) {
        // 两个后端读同一份加窗数据。直接比较线性量，不再重复滤波、寻峰或编解码。
        if (req.value("CompareAgainst", std::string("Preview")) != "Preview")
            throw std::invalid_argument("Compare uses the FP32 preview");
        const auto bins = linear_spectrum(hw, samples, window, SpectrumMode::Preview);
        double delta = 0;
        size_t worst = 0;
        for (size_t k = 0; k < spectrum.size(); ++k) {
            const double error = std::abs(spectrum[k] - bins[k]);
            if (error > delta) { delta = error; worst = k; }
        }
        reply["Comparison"] = {{"Backend", "CPU-FP32"}, {"MaxDeltaLsb", delta * 2147483648.},
                               {"Bin", worst}, {"ReferenceFs", spectrum[worst]}, {"ActualFs", bins[worst]}};
        if (req.value("IncludeLinear", false)) reply["Comparison"]["SpectrumLinearBase64"] = packed(bins);
    }

    // APx AverageAccumulatorBase: cumulative mean until N, then weight 1/N.
    // Average calibrated power before either log conversion or peak estimation.
    next.count = 1;
    if (next.averages > 1) {
        const bool continuing = same_path && !reset_average && history.window == kind && history.precision == precision &&
                                history.averages == next.averages &&
                                history.power.size() == spectrum.size();
        if (continuing) {
            next.count = std::min(history.count + 1, next.averages);
        }
        const double weight = 1.0 / next.count;
        next.power.resize(spectrum.size());
            for (size_t k = 0; k < spectrum.size(); ++k) {
                const double power = spectrum[k] * spectrum[k];
                next.power[k] = continuing ? history.power[k] * (1.0 - weight) + power * weight
                                           : power;
            }
        for (size_t k = 0; k < spectrum.size(); ++k) {
            spectrum[k] = std::sqrt(next.power[k]);
        }
    }

    reply["Averages"] = next.averages;
    reply["AverageCount"] = next.count;

    const bool refine = next.averages == 1 && req.value("RefinePeak", true);
    const auto peak = spectral_peak(spectrum, samples, window.sum, bin_hz, preview, refine);
    reply["PeakHz"] = peak ? J(peak->hz) : J(nullptr);
    reply["PeakDbfs"] = peak ? J(peak->dbfs) : J(nullptr);
    if (peak && peak->refined) reply["PeakRefined"] = true;

    // 线性频谱是原始读数，只有显示层才可设下限。精密模式中的零用单独的显示值表示。
    if (req.value("IncludeLinear",false)) reply["SpectrumLinearBase64"]=packed(spectrum);
    for (auto &amplitude : spectrum) {
        if (preview) amplitude = amplitude > 1e-9 ? 20.0 * std::log10(amplitude) : -180.0;
        else amplitude = amplitude > 0 ? 20.0 * std::log10(amplitude) : -600.0;
    }

    reply["Window"] = kind;
    reply["EnbwHz"] = window.enbw_bins * bin_hz;
    reply["Coupling"] = coupling;
    reply["HighPassHz"] = next.hp;
    reply["LowPassHz"] = next.lp;
    reply["HighPassType"] = next.hp_type;
    reply["LowPassType"] = next.lp_type;
    reply["LowPassAuto"] = auto_lp;
    reply["BandwidthHz"] = limit;
    reply["BinHz"] = bin_hz;
    reply["SpectrumDbfsBase64"] = packed(spectrum);
    return next;
}

} // namespace detail
} // namespace bx71
