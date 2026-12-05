#include "measure_math.hpp"
#include "signal.hpp"
#include <array>
#include <functional>
#include <map>
#include <numeric>

using namespace sweep_dsp;

Wave measure_harmonic_reference(const Wave &reference, int acquired, int rate, const J &cfg, double start, double stop,
    double &gain, bool state_reference, Wave *external_reference) {
    double f1 = std::clamp(start, 5., rate * .40);
    double f2 = std::max(f1 + 10, stop);
    double f3 = std::min(rate * .5, f2 * 1.1);
    double duration = std::clamp(cfg.value("DurationSeconds", 1.), .1, 15.);
    double period = duration / std::log(f3 / f1);
    auto time = [&](double hz) { return period * std::log(hz / f1); };
    double orders = std::clamp(std::floor(std::pow(f3 / f1, acquired / (2 * duration * rate)) - .25), 2., 20.);
    double external_fade = time(f2);
    double internal_fade = time(std::max(f2, std::min(rate * .5 / 1.1, f2 * orders)));
    double internal_end = time(std::min(rate * .5, f3 * orders));
    const ChirpSpan drive(rate,0,duration,external_fade);
    const ChirpSpan inverse(rate,0,internal_end,internal_fade);
    const int external_count = drive.count, internal_count = inverse.count;
    if ((!state_reference && internal_count <= external_count) || external_count > static_cast<int>(reference.size()))
        return {};
    auto fade = [](double t, double begin, double end) {
        if (t <= begin) return 1.;
        if (t >= end) return 0.;
        double w = .5 + .5 * std::cos(pi * (t - begin) / (end - begin));
        return w * w;
    };
    const J &channels = cfg.at("Channels");
    int eq = channels.value("EqMode", 0);
    GainCurve curve(eq ? channels.at("EqTable") : J(nullptr));
    double hz = f1, step = std::exp(1 / (period * rate));
    double coefficient = tau * f1 * period;
    Wave original(external_count), extended(internal_count);
    for (int i = 0; i < std::max(external_count, internal_count); ++i, hz *= step) {
        if ((i & 65535) == 0) checkpoint();
        double t = static_cast<double>(i) / rate;
        double sample = std::sin(coefficient * (std::exp(t / period) - 1));
        if (eq) sample *= peak_gain(curve.gain(hz));
        if (i < external_count) original[i] = sample * (i < drive.tail_start ? 1. : fade(t, external_fade, duration));
        if (i < internal_count) extended[i] = sample * (i < inverse.tail_start ? 1. : fade(t, internal_fade, internal_end));
    }
    auto onset = std::find_if(reference.begin(), reference.end(), [](double v) { return v != 0.; });
    int first = static_cast<int>(onset - reference.begin());
    // A generated sweep can be preceded by zeros, and its sine starts at zero
    // unless the DAC also emits DC. Fit gain and offset to the actual waveform.
    // Keep the captured reference path for unrelated or resampled waveforms.
    int offset = -1;
    double best = 1e-8;
    double sx = std::accumulate(original.begin(), original.end(), 0.);
    double xx = std::inner_product(original.begin(), original.end(), original.begin(), 0.);
    double variance = xx - sx * sx / external_count;
    for (int i : {0, first, std::max(0, first - 1)}) {
        if (i + external_count > static_cast<int>(reference.size()) || variance <= 0) continue;
        double sy = 0, yy = 0, xy = 0;
        for (int k = 0; k < external_count; ++k) {
            double y = reference[i + k];
            sy += y;
            yy += y * y;
            xy += original[k] * y;
        }
        double energy = yy - sy * sy / external_count;
        double covariance = xy - sx * sy / external_count;
        if (energy <= 0) continue;
        double error = 1 - covariance * covariance / (variance * energy);
        if (error < best) {
            best = error;
            offset = i;
            gain = covariance / variance;
        }
    }
    if (offset < 0) return {};
    if (state_reference) {
        for (double &v : extended) v *= gain;
        if (external_reference) {
            for (double &v : original) v *= gain;
            *external_reference = std::move(original);
        }
        return extended;
    }
    Wave result = reference;
    result.resize(std::max(result.size(), static_cast<std::size_t>(offset + internal_count)));
    for (int i = 0; i < internal_count; ++i) {
        if (i < external_count) extended[i] -= original[i];
        result[offset + i] += gain * extended[i];
    }
    return result;
}

Wave measure_excise(Wave &ir, int peak, int offset, int rate, double stop, bool remove_from_impulse) {
    const int radius = std::max(8, rate / 1000), length = 2 * radius;
    const int start = peak + offset - radius;
    if (start < 0 || start + length > static_cast<int>(ir.size())) return {};
    double matrix[6][7]{};
    for (int i = 0; i < length; ++i) {
        double x = 2. * i / (length - 1) - 1;
        double powers[11]{1};
        for (int j = 1; j <= 10; ++j) powers[j] = powers[j - 1] * x;
        for (int a = 0; a < 6; ++a) {
            for (int b = 0; b < 6; ++b) matrix[a][b] += powers[a + b];
            matrix[a][6] += ir[start + i] * powers[a];
        }
    }
    for (int col = 0; col < 6; ++col) {
        int pivot = col;
        for (int i = col + 1; i < 6; ++i)
            if (std::abs(matrix[i][col]) > std::abs(matrix[pivot][col])) pivot = i;
        if (pivot != col) for (int j = col; j <= 6; ++j) std::swap(matrix[col][j], matrix[pivot][j]);
        double diagonal = matrix[col][col];
        for (int j = col; j <= 6; ++j) matrix[col][j] /= diagonal;
        for (int i = 0; i < 6; ++i) if (i != col) {
            double factor = matrix[i][col];
            for (int j = col; j <= 6; ++j) matrix[i][j] -= factor * matrix[col][j];
        }
    }
    Wave poly(length), detrended(length);
    for (int i = 0; i < length; ++i) {
        double x = 2. * i / (length - 1) - 1, fit = 0;
        for (int j = 5; j >= 0; --j) fit = fit * x + matrix[j][6];
        poly[i] = fit;
        detrended[i] = ir[start + i] - fit;
    }
    if (!remove_from_impulse) return detrended;
    Spectrum spec = spectrum(detrended, length);
    transform(spec);
    int edge = static_cast<int>(std::ceil(stop / rate * length));
    int bins = std::clamp(static_cast<int>(std::min(std::floor(.8 * edge), static_cast<double>(edge - 5))), 0, radius + 1);
    for (int k = 0; k < bins; ++k) {
        spec[k] = {};
        if (k > 0 && k < length - k) spec[length - k] = {};
    }
    transform(spec, true);
    for (int i = 0; i < length; ++i) ir[start + i] = spec[i].real() + poly[i];
    return detrended;
}

namespace {
void detrend(Wave &samples) {
    double midpoint = .5 * (samples.size() - 1), sum = 0, xy = 0, xx = 0;
    for (std::size_t i = 0; i < samples.size(); ++i) {
        double x = i - midpoint;
        sum += samples[i];
        xy += x * samples[i];
        xx += x * x;
    }
    double mean = sum / samples.size(), slope = xy / xx;
    for (std::size_t i = 0; i < samples.size(); ++i) samples[i] -= mean + slope * (i - midpoint);
}

J harmonic_point(double hz, double level, double ratio_db, bool valid) {
    J p = point(hz, level, ratio_db, ratio_db, missing_value, missing_value, valid);
    p["Ch1PhaseDeg"] = nullptr;
    p["Ch2PhaseDeg"] = nullptr;
    p["MeasuredPhaseDeg"] = nullptr;
    return p;
}
}

void measure_harmonics(J &result, const Wave &ir, int peak, int length, int raw_length, int rate, const J &cfg,
    double start, double stop, const Spectrum &linear, const std::function<double(double)> &excitation) {
    double f1 = std::clamp(start, 5., rate * .40), f2 = std::max(f1 + 10, stop);
    bool ap_chirp = cfg.value("ChirpType", 0) == 0;
    double end_hz = ap_chirp ? std::min(rate * .49, f2 * 1.05) : std::min(rate * .5, f2 * 1.1);
    double duration = std::clamp(cfg.value("DurationSeconds", 1.), .1, 15.);
    if (end_hz / f1 < 2.2) return;
    double possible = std::pow(end_hz / f1, length / (2 * duration * rate)) - .25;
    int max_orders = static_cast<int>(std::clamp(std::floor(possible), 2., 20.));
    double samples_neper = std::floor(duration * rate) / std::log(end_hz / f1);
    int n = static_cast<int>(ir.size());
    int harmonics_fft = good_length(std::max(raw_length >> 3, 1024)), half = harmonics_fft / 2;
    std::map<int, Wave> decimated;
    for (int order = 2; order <= 20; ++order) {
        int left = static_cast<int>(std::round(samples_neper * std::log(order + .25)));
        int middle = static_cast<int>(std::round(samples_neper * std::log(order)));
        int right = static_cast<int>(std::round(samples_neper * std::log(order - .25)));
        int first = peak - left, last = peak - right, count = last - first + 1;
        int local = left - middle;
        bool in_bounds = first >= 0 && last < n;
        if (!in_bounds && (order <= max_orders || left >= n - 64)) continue;
        if (count < 4 || local < 0 || local >= count) continue;
        Wave samples(count);
        for (int i = 0; i < count; ++i) samples[i] = ir[((first + i) % n + n) % n];
        detrend(samples);
        int use = std::min(count, harmonics_fft), shift = std::clamp(local - harmonics_fft / 2, 0, count - use);
        auto win = impulse_window(use, local - shift);
        Spectrum spec(harmonics_fft);
        for (int i = 0; i < use; ++i) spec[i] = samples[i + shift] * win[i];
        transform(spec);
        Wave values(half + 1);
        int blocks = (half + 1) / order;
        for (int i = 0; i < blocks; ++i) {
            double sum = 0;
            for (int k = 0; k < order; ++k) sum += std::abs(spec[i * order + k]);
            values[i] = sum / order;
        }
        decimated.emplace(order, std::move(values));
    }
    if (decimated.empty()) return;

    bool dense = cfg.value("OutputPoints", 200) == 0;
    double df = static_cast<double>(rate) / harmonics_fft;
    int start_bin = std::max(1, static_cast<int>(std::floor(f1 / df)));
    int stop_bin = std::min((half - 1) / 2, static_cast<int>(std::floor(f2 / df)));
    Wave frequencies;
    std::vector<bool> valid;
    if (dense) {
        for (int k = start_bin; k <= stop_bin; ++k) {
            frequencies.push_back(k * df);
            valid.push_back(true);
        }
    } else {
        for (const J &p : result.at("ResponsePoints")) {
            frequencies.push_back(scalar(p.at("FrequencyHz")));
            valid.push_back(p.at("IsValid").get<bool>());
        }
    }
    if (frequencies.empty()) return;
    double lin_df = static_cast<double>(rate) / linear.size();
    int lin_max = static_cast<int>(linear.size()) / 2 - 1;
    std::map<int, Wave> products;
    for (const auto &item : decimated) products.emplace(item.first, Wave(frequencies.size(), missing_value));
    J h2 = J::array(), h3 = J::array(), thd = J::array();
    bool any_thd = false;
    for (std::size_t i = 0; i < frequencies.size(); ++i) {
        double hz = frequencies[i], pos = std::clamp(hz / lin_df, 1., static_cast<double>(lin_max));
        int lo = static_cast<int>(pos);
        double mag = std::abs(linear[lo]);
        if (lo < lin_max && pos != lo) mag += (pos - lo) * (std::abs(linear[lo + 1]) - mag);
        if (!std::isfinite(mag) || mag < 1e-12) mag = 1e-12;
        double fund = mag * std::pow(10., excitation(std::clamp(hz, f1, f2)) / 20);
        double sum = 0, h2_db = missing_value, h3_db = missing_value, h2_ratio = missing_value, h3_ratio = missing_value;
        bool any = false;
        for (auto &[order, values] : decimated) {
            double target = order * hz;
            if (!valid[i] || target >= rate * .5 || (!dense && target > f2)) continue;
            int max_bin = (half - 1) / order;
            if (max_bin < 1) continue;
            double relative;
            if (dense) {
                int k = start_bin + static_cast<int>(i);
                if (k > max_bin) continue;
                relative = values[k];
            } else {
                double p = hz / df;
                if (p < .5 || p > max_bin + .5) continue;
                int k = std::clamp(static_cast<int>(std::floor(p)), 1, max_bin);
                relative = values[k] + std::clamp(p - k, 0., 1.) * (values[std::min(k + 1, max_bin)] - values[k]);
            }
            if (!std::isfinite(relative)) continue;
            double harmonic = relative * std::pow(10., excitation(std::clamp(target, f1, f2)) / 20);
            double level = 20 * std::log10(std::max(harmonic, 1e-15));
            products.at(order)[i] = level;
            if (order <= max_orders) { sum += harmonic * harmonic; any = true; }
            if (order == 2) {
                h2_db = level;
                h2_ratio = 20 * std::log10(std::max(harmonic / std::max(fund, 1e-15), 1e-15));
            }
            if (order == 3) {
                h3_db = level;
                h3_ratio = 20 * std::log10(std::max(harmonic / std::max(fund, 1e-15), 1e-15));
            }
        }
        h2.push_back(harmonic_point(hz, h2_db, h2_ratio, std::isfinite(h2_db)));
        h3.push_back(harmonic_point(hz, h3_db, h3_ratio, std::isfinite(h3_db)));
        double ratio = any && fund > 1e-15 ? std::sqrt(sum / (sum + fund * fund)) : missing_value;
        double thd_db = std::isfinite(ratio) ? 20 * std::log10(std::max(ratio, 1e-15)) : missing_value;
        J point = harmonic_point(hz, any ? 20 * std::log10(std::max(std::sqrt(sum), 1e-15)) : missing_value, thd_db, any);
        point["Ch1ThdNPercent"] = number(100 * ratio);
        point["Ch1ThdNDb"] = number(thd_db);
        thd.push_back(std::move(point));
        any_thd = any_thd || any;
    }
    if (decimated.count(2)) result["Harmonic2Points"] = std::move(h2);
    if (decimated.count(3)) result["Harmonic3Points"] = std::move(h3);
    if (any_thd) result["ThdVsFreqPoints"] = std::move(thd);
    J levels = J::object();
    for (const auto &[order, values] : products)
        if (std::any_of(values.begin(), values.end(), [](double v) { return std::isfinite(v); }))
            levels[std::to_string(order)] = trace(frequencies, values);
    if (!levels.empty()) result["ProductLevels"] = std::move(levels);
}
