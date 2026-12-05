#include "measure_math.hpp"
#include "rf_chirp.hpp"
#include <functional>
#include <map>
#include <numeric>

using namespace sweep_dsp;

void measure_fast(J &result, const Wave &input, const Wave &reference, int rate, const J &config,
    const FastPlan &plan, int delay);
void measure_harmonics(J &result, const Wave &ir, int peak, int length, int raw_length, int rate, const J &cfg,
    double start, double stop, const Spectrum &linear, const std::function<double(double)> &excitation);
Wave measure_harmonic_reference(const Wave &reference, int acquired, int rate, const J &cfg, double start, double stop,
    double &gain, bool state_reference, Wave *external_reference = nullptr);
Wave measure_excise(Wave &ir, int peak, int offset, int rate, double stop, bool remove_from_impulse = true);

namespace {
struct InvalidSignal : std::runtime_error { using std::runtime_error::runtime_error; };
double max_abs(const Wave &values) {
    double peak = 0;
    for (double v : values) {
        if (!std::isfinite(v)) throw std::runtime_error("Chirp samples must be finite.");
        peak = std::max(peak, std::abs(v));
    }
    return peak;
}

double dbfs(double peak) { return 20 * std::log10(std::max(peak, 1e-9)); }

double reference_level(const Wave &samples, int from, int to) {
    int trim = static_cast<int>((to - from + 1) * .05);
    from += trim;
    to -= trim;
    double sum = 0, squares = 0;
    for (int i = from; i <= to; ++i) {
        sum += samples[i];
        squares += samples[i] * samples[i];
    }
    int count = to - from + 1;
    return dbfs(std::sqrt(2 * std::max(0.0, squares / count - (sum / count) * (sum / count))));
}

std::pair<Wave, Wave> envelope(const Wave &samples, int rate, double start, double stop) {
    int low = 0, high = static_cast<int>(samples.size()) - 1;
    while (low < high && samples[low] == 0) ++low;
    while (high > low && samples[high] == 0) --high;
    int guard = std::min(rate / 200, (high - low) / 20);
    low = std::max(1, low + guard);
    high = std::min(static_cast<int>(samples.size()) - 2, high - guard);
    std::map<int, Wave> bands;
    int previous = -1, trough = -1;
    double previous_time = 0;
    auto extremum = [&](int i, double w) {
        double center = samples[i];
        double cosine = (center - .5 * (samples[i - 1] + samples[i + 1])) / (1 - std::cos(w));
        double sine = (samples[i + 1] - samples[i - 1]) / (2 * std::sin(w));
        return center - cosine + std::copysign(std::hypot(cosine, sine), cosine);
    };
    for (int i = low; i <= high; ++i) {
        if (samples[i] <= samples[i - 1] && samples[i] < samples[i + 1]) trough = i;
        if (samples[i] < samples[i - 1] || samples[i] <= samples[i + 1]) continue;
        double curvature = samples[i - 1] - 2 * samples[i] + samples[i + 1];
        double time = i + (samples[i - 1] - samples[i + 1]) / (2 * curvature);
        if (previous >= 0 && trough > previous) {
            double hz = rate / (time - previous_time);
            if (hz >= start && hz <= stop && hz < rate * .49) {
                double w = tau * hz / rate;
                double amplitude = (extremum(i, w) - extremum(trough, w)) * .5;
                if (amplitude > 1e-9 && std::isfinite(amplitude))
                    bands[static_cast<int>(std::nearbyint(12 * std::log2(hz / start)))].push_back(dbfs(amplitude));
            }
        }
        previous = i;
        previous_time = time;
    }
    if (bands.size() < 3) return {};
    Wave hz, db;
    for (auto &[band, values] : bands) {
        std::sort(values.begin(), values.end());
        hz.push_back(start * std::pow(2, band / 12.0));
        db.push_back(values[values.size() / 2]);
    }
    Wave inner(db.begin() + 1, db.end() - 1);
    std::sort(inner.begin(), inner.end());
    if (inner[(inner.size() - 1) * 9 / 10] - inner[(inner.size() - 1) / 10] < .35)
        return {{hz.front()}, {inner[inner.size() / 2]}};
    return {hz, db};
}

void multiply(const Spectrum &response, Spectrum &inverse, int from, int end) {
    // 直接在反卷积缓冲中逐频格复乘，不再构造两份中间数组。
    for (int k=from; k<end; ++k) {
        if (!((k-from)&32767)) checkpoint();
        inverse[k] *= response[k];
    }
}

Wave harmonic_impulse(const Wave &reference, const Wave &input, const Spectrum &response, int rate,
    const J &cfg, double start, double stop) {
    double gain = 0;
    auto extended = measure_harmonic_reference(reference, static_cast<int>(input.size()), rate, cfg, start, stop, gain, false);
    if (extended.empty()) return {};
    int n = good_length(std::max(static_cast<int>(extended.size()), static_cast<int>(response.size())));
    Spectrum inverse = spectrum(extended, n);
    Wave{}.swap(extended);
    transform(inverse);
    int half = n / 2;
    int lo = std::clamp(static_cast<int>(std::round(start / rate * n)), 1, half - 2);
    int hi = std::clamp(static_cast<int>(std::round(stop / rate * n)), lo + 1, half - 1);
    double max_mag = 0;
    for (int i = lo; i <= hi; ++i) max_mag = std::max(max_mag, std::abs(inverse[i]));
    double minimum = std::max(max_mag * 1e-6, 1e-30);
    double low_cap = 100 / std::max(std::abs(inverse[lo]), minimum);
    double high_cap = 1.1 / std::max(std::abs(inverse[hi]), minimum);
    inverse[0] = 0;
    for (int k = 1; k <= half; ++k) {
        double magnitude = std::abs(inverse[k]);
        if (magnitude < minimum) { inverse[k] = 0; continue; }
        double gain = 1 / magnitude;
        if (k <= lo) gain = std::min(gain, low_cap);
        else if (k > hi) gain = std::min(gain, high_cap);
        inverse[k] = (k % 2 ? -gain : gain) * std::conj(inverse[k]) / magnitude;
    }
    if (n == static_cast<int>(response.size())) multiply(response, inverse, 1, half + 1);
    else {
        Spectrum padded = spectrum(input, n);
        transform(padded);
        multiply(padded, inverse, 1, half + 1);
    }
    for (int k = 1; k < half; ++k) inverse[n - k] = std::conj(inverse[k]);
    transform(inverse, true);
    Wave ir(n);
    for (int i = 0; i < n; ++i) ir[i] = inverse[i].real();
    return ir;
}

Wave energy(const Wave &ir) {
    int n = power_two(std::max(64, static_cast<int>(ir.size())));
    Spectrum analytic = spectrum(ir, n);
    transform(analytic);
    for (int k = 1; k < n / 2; ++k) analytic[k] *= 2;
    std::fill(analytic.begin() + n / 2 + 1, analytic.end(), Complex{});
    transform(analytic, true);
    Wave result(ir.size());
    double peak = 1e-12;
    for (std::size_t i = 0; i < ir.size(); ++i) {
        result[i] = std::abs(analytic[i]);
        peak = std::max(peak, result[i]);
    }
    for (double &value : result) value = 20 * std::log10(std::max(value / peak, 1e-6));
    return result;
}

double bessel(double x) {
    double out = 1, term = 1;
    for (int k = 1; k < 40; ++k) {
        term *= .25 * x * x / (k * k);
        out += term;
        if (term <= 1e-16 * out) break;
    }
    return out;
}

double fractional_peak(const Wave &ir, int peak) {
    auto evaluate = [&](double pos) {
        int base = static_cast<int>(std::floor(pos));
        double frac = pos - base;
        if (frac == 0) return base >= 0 && base < static_cast<int>(ir.size()) ? ir[base] : 0.;
        double accum = 0, weights = 0;
        for (int j = -63; j <= 63; ++j) {
            double x = j - frac, u = x / 63.5;
            double weight = std::abs(u) <= 1 ? (std::sin(pi * x) / (pi * x)) * bessel(10.4 * std::sqrt(1 - u * u)) : 0.;
            if (base + j >= 0 && base + j < static_cast<int>(ir.size())) accum += ir[base + j] * weight;
            weights += weight;
        }
        return accum / weights;
    };
    double best = peak;
    for (double step = .5; step >= 1. / 256; step *= .5) {
        double a = std::abs(evaluate(best - step)), b = std::abs(evaluate(best)), c = std::abs(evaluate(best + step));
        if (a > b && a >= c) best -= step;
        else if (c > b && c > a) best += step;
    }
    return best;
}

double linear_magnitude(const Spectrum &linear, double hz, double bin) {
    double pos = std::clamp(hz / bin, 1.0, linear.size() / 2.0 - 1.0);
    int lo = static_cast<int>(pos);
    double a = std::abs(linear[lo]);
    if (pos != lo) a += (pos - lo) * (std::abs(linear[lo + 1]) - a);
    return a;
}

Wave phases(const Spectrum &linear, const Wave &freqs, double bin, int delay, int mode) {
    auto floor_bin = [&](double hz) { return std::clamp(static_cast<int>(std::floor(hz / bin)), 1, static_cast<int>(linear.size()) / 2 - 2); };
    auto phase = [&](int k) { return angle(std::arg(linear[k]) * (180 / pi)); };
    bool unwrap = mode >= 2;
    int cursor = floor_bin(freqs.front());
    double previous = phase(cursor), unwrapped = previous;
    Wave result;
    for (double hz : freqs) {
        int low = floor_bin(hz);
        double p = phase(low);
        while (unwrap && cursor < low) {
            double next = phase(++cursor);
            unwrapped += angle(next - previous);
            previous = next;
        }
        double pos = hz / bin;
        double value = (unwrap ? unwrapped : p) + std::clamp(pos - low, 0.0, 1.0) * angle(phase(low + 1) - p);
        if (mode != 0) value -= pos * (360.0 * delay / linear.size());
        result.push_back(unwrap ? value : chirp_wrapped(value));
    }
    return result;
}

J leakage_ratio(const Wave &driven, const Wave &leakage, const Wave &hz, int rate) {
    int n = power_two(static_cast<int>(std::max(driven.size(), leakage.size())));
    if (n < 2) throw std::runtime_error("Two complete sweep captures are required.");
    Spectrum a = spectrum(driven, n), b = spectrum(leakage, n);
    transform(a);
    transform(b);
    Wave values;
    for (double f : hz) {
        double center = f * n / rate;
        int lo = std::clamp(static_cast<int>(std::nearbyint(center * std::exp2(-1. / 48))), 1, n / 2);
        int hi = std::clamp(static_cast<int>(std::nearbyint(center * std::exp2(1. / 48))), lo, n / 2);
        double a_power = 0, b_power = 0;
        for (int k = lo; k <= hi; ++k) {
            a_power += std::norm(a[k]);
            b_power += std::norm(b[k]);
        }
        values.push_back(a_power > 0 ? 10 * std::log10(b_power / a_power) : missing_value);
    }
    return trace(hz, values);
}

// 通用测量请求在入口处解码。RF 直接传入采集数组，同一频段的两个响应共用参考 FFT。
J channel(const J &request, const J &cfg, int rate, const FastPlan *plan, double start, double stop,
          Wave input, Wave reference, bx71::ChirpResponse *rf = nullptr, Spectrum *shared = nullptr) {
    int nx = static_cast<int>(reference.size()), ny = static_cast<int>(input.size());
    if (std::min(nx, ny) < 1024) throw InvalidSignal("Chirp excitation and response need at least 1024 samples.");
    if (std::max(nx, ny) > 4000000) throw std::runtime_error("Chirp exceeds the firmware sample limit.");
    int type = cfg.value("ChirpType", 0);
    int offset = request.value("LeakageOffsetSamples", 0);
    const J null;
    const J &prefix = field(cfg, "LogChirpDcPrefixSamples", null);
    bool state_capture = !prefix.is_null();
    int raw_length = ny, planned_length = ny;
    Wave full_input, full_reference;
    bool clips = max_abs(input) >= .999;
    double trim = std::pow(10.0, request.value("InputGainDb", 0.0) / 20);
    if (!std::isfinite(trim)) throw std::invalid_argument("Invalid input trim.");
    if (trim != 1) for (double &v : input) v *= trim;
    if (state_capture) {
        long long lead = std::abs(static_cast<long long>(offset));
        if (type != 1 || cfg.value("OpenLoop", false) || !prefix.is_number_integer()
            || prefix < 1 || prefix > ny - 1024 || lead > ny - 1024 - prefix.get<int>()
            || (offset < 0 && lead > nx - 1024))
            throw std::invalid_argument("Invalid APx Log Chirp acquisition prefix or channel stagger.");
        int dc_length = prefix.get<int>();
        int begin = offset < 0 ? static_cast<int>(lead) : 0;
        planned_length = raw_length - dc_length;
        ny = planned_length - static_cast<int>(lead);
        // APx500 State 10.0 measures DC before each channel's own delayed start.
        auto dc = input.begin() + begin;
        double average = std::accumulate(dc, dc + dc_length, 0.) / dc_length;
        full_input = std::move(input);
        auto first = full_input.begin() + begin + dc_length;
        input.assign(first, first + ny);
        for (double &v : input) v -= average;
        if (begin != 0) {
            if (std::any_of(reference.begin(), reference.begin() + begin, [](double v) { return v != 0.; }))
                throw std::invalid_argument("APx Log Chirp reference is missing its channel stagger padding.");
            full_reference = std::move(reference);
            reference.assign(full_reference.begin() + begin, full_reference.end());
            nx = static_cast<int>(reference.size());
        }
    }
    double peak = max_abs(reference);
    if (peak <= 1e-6) throw InvalidSignal("The reference excitation is silent.");
    int left = 0, right = nx - 1;
    while (std::abs(reference[left]) < peak * .05) ++left;
    while (std::abs(reference[right]) < peak * .05) --right;
    if (right - left + 1 < 1024) throw InvalidSignal("The active reference is shorter than 1024 samples.");
    if (ny < static_cast<int>((right - left + 1) * .90)) throw InvalidSignal("The response recording is truncated.");
    double ref_db = reference_level(reference, left, right);
    if (ref_db < -90) throw InvalidSignal("The reference excitation is invalid or silent.");
    if (dbfs(std::sqrt(2 * std::inner_product(input.begin(), input.end(), input.begin(), 0.) / ny)) < -90)
        throw InvalidSignal("No valid Chirp response was detected.");
    int before = static_cast<int>(.05 * rate);
    double inverse_reference_gain = 0;
    Wave state_reference, external_reference;
    if (state_capture) {
        state_reference = measure_harmonic_reference(reference, planned_length, rate, cfg, start, stop,
                                                     inverse_reference_gain, true, &external_reference);
        if (state_reference.empty() || inverse_reference_gain <= 0)
            throw InvalidSignal("The reference does not match the configured APx Log Chirp.");
    }
    const Wave &inverse_reference = state_capture ? state_reference : reference;
    int n = plan ? power_two(std::max(4096, std::max(nx, ny) + std::min(nx, ny) / 2))
        : good_length(std::max({static_cast<int>(inverse_reference.size()), planned_length, 2 * before + 2}));
    int half = n / 2;
    Spectrum linear_correction;
    if (state_capture) {
        Spectrum external = spectrum(external_reference, n);
        Wave{}.swap(external_reference);
        transform(external);
        linear_correction.resize(half / 2 + 1);
        for (int k = 0; k <= half / 2; ++k) linear_correction[k] = external[2 * k];
    }
    Spectrum local_reference;
    Spectrum &x = shared ? *shared : local_reference;
    if (x.empty()) {
        x = spectrum(inverse_reference, n);
        transform(x);
    } else if (x.size() != size_t(n)) throw std::logic_error("Mismatched paired FFT length");
    Wave{}.swap(state_reference);
    Spectrum y = spectrum(input, n);
    transform(y);
    Spectrum h(n);
    double bin = static_cast<double>(rate) / n;
    int kb = std::clamp(static_cast<int>(std::ceil(std::max(20., start) / bin)), 1, half - 2);
    int ke = std::clamp(static_cast<int>(std::floor(stop / bin)), kb + 1, half - 1);
    double max_power = 0;
    for (int k = kb; k <= ke; ++k) max_power = std::max(max_power, std::norm(x[k]));
    if (max_power <= 1e-18) throw InvalidSignal("The reference has no valid AC energy in the sweep band.");
    double min_mag = std::sqrt(max_power) * 1e-6;
    bool ap_chirp = type == 0;
    double linear_dc = 0;
    Spectrum ref_ir;
    Wave reference_magnitude;
    Wave harmonics;
    if (plan) {
        double eps = std::max(max_power * 1e-7, 1e-18);
        for (int k = 0; k < n; ++k) h[k] = std::conj(x[k]) / (std::norm(x[k]) + eps);
        multiply(y, h, 0, n);
    } else {
        int checked = 0, active = 0;
        for (int k = kb; k <= ke; k += std::max(1, (ke - kb) / 256)) {
            ++checked;
            if (std::norm(x[k]) >= max_power * std::pow(10., -4.5)) ++active;
        }
        if (checked > 8 && active * 4 < checked) throw InvalidSignal("Reference is not a broadband Chirp.");
        int lo = std::clamp(static_cast<int>(std::round(start / rate * n)), 1, half - 2);
        int hi = std::clamp(static_cast<int>(std::round(stop / rate * n)), lo + 1, half - 1);
        double low_limit = 100 / std::max(std::abs(x[lo]), min_mag);
        double high_limit = 1.1 / std::max(std::abs(x[hi]), min_mag);
        // The bounded DC inverse contributes a constant to the time-domain
        // response. Include it in the linear gate, whose FFT spreads a DC
        // omission into the first measured frequencies.
        const double dc_mag = std::abs(x[0].real());
        double dc_inverse = dc_mag >= min_mag ? std::copysign(std::min(1. / dc_mag, low_limit), x[0].real()) : 0.;
        if (type == 1) linear_dc = y[0].real() * dc_inverse / n;
        if (state_capture) {
            h[0] = n * linear_dc;
            linear_dc = 0;
        }
        if (ap_chirp) ref_ir.resize(n);
        for (int k = 1; k <= half; ++k) {
            double mag = std::abs(x[k]);
            if (mag < min_mag) continue;
            double inverse_mag = 1 / mag;
            if (k <= lo) inverse_mag = std::min(inverse_mag, low_limit);
            else if (k > hi) inverse_mag = std::min(inverse_mag, high_limit);
            h[k] = (k % 2 ? -inverse_mag : inverse_mag) * std::conj(x[k]) / mag;
            if (ap_chirp) {
                ref_ir[k] = x[k] * h[k];
                if (k < half) ref_ir[n - k] = std::conj(ref_ir[k]);
            }
        }
        if (state_capture) {
            // APx inverts the external reference multiplied by the capped
            // internal inverse, taking every second bin for the half-length FFT.
            for (int k = 0; k <= half / 2; ++k) {
                Complex denominator = linear_correction[k] * (k == 0 ? Complex(dc_inverse) : h[2 * k]);
                linear_correction[k] = denominator == Complex{} ? Complex(missing_value, missing_value) : 1. / denominator;
            }
        }
        multiply(y, h, 1, half + 1);
        for (int k = 1; k < half; ++k) h[n - k] = std::conj(h[k]);
        reference_magnitude.resize(half + 1);
        for (int k = 0; k <= half; ++k) reference_magnitude[k] = std::abs(x[k]);
    }
    Spectrum{}.swap(local_reference);
    if (!state_capture && type == 1 && cfg.value("ExtractHarmonics", true))
        harmonics = harmonic_impulse(reference, input, y, rate, cfg, start, stop);
    Spectrum{}.swap(y);
    if (ap_chirp) transform(ref_ir, true);
    transform(h, true);
    Wave ir(n);
    int global = 0, found = 0, search = plan ? 0 : std::max(0, half - before);
    double sum_sq = 0, top = 0, local = 0;
    for (int i = 0; i < n; ++i) {
        if ((i & 65535) == 0) checkpoint();
        ir[i] = h[i].real();
        sum_sq += ir[i] * ir[i];
        double a = std::abs(ir[i]);
        if (a > top) { top = a; global = i; }
        if (i >= search && a > local) { local = a; found = i; }
    }
    Spectrum{}.swap(h);
    // AP 状态采集从零点前 50 ms 查找峰。即使窗外出现更强的早到分量，
    // 也不可把窗外峰重新选为时延参考，或移动发布的时间原点。
    if (!state_capture && top > 2 * local) { local = top; found = global; }
    if (local <= 1e-6 || local < 6 * std::sqrt(sum_sq / n))
        throw InvalidSignal("The reference and response have no valid correlated impulse peak.");
    int delay = plan ? (found <= half ? found : found - n) : found - half;
    double fractional = plan ? delay : fractional_peak(ir, found) - half;
    Wave xtalk_ir;
    int harmonic_peak = harmonics.empty() ? found : static_cast<int>(harmonics.size()) / 2 + delay;
    if (!harmonics.empty() && (harmonic_peak < 0 || harmonic_peak >= static_cast<int>(harmonics.size()))) {
        harmonics.clear();
        harmonic_peak = found;
    }
    if (!plan && offset) {
        // APx copies the linear IR and extracts the harmonics before
        // modifying its working IR for the staggered crosstalk result.
        if (!state_capture && type == 1 && cfg.value("ExtractHarmonics", true) && harmonics.empty()) harmonics = ir;
        xtalk_ir = measure_excise(ir, found, offset, rate, stop, !state_capture);
    }
    int first = state_capture ? search-half :
        std::max(-half, std::min(0, delay) - (plan ? static_cast<int>(std::ceil(rate * .010)) : before));
    int last = half - 1;
    if (plan) {
        int tail = static_cast<int>(rate * std::clamp(cfg.value("ResponseTailMs", 350) / 1000., .1, 3.));
        last = std::min(last, std::max(0, delay) + tail);
    }
    J result;
    if (rf) {
        // 直接保留原始刻度，不做 Base64 往返，也不计算未发布的能量曲线和群延迟。
        rf->first = first;
        rf->delay = delay;
        rf->fractional = fractional;
        rf->peak = local;
        rf->impulse.assign(ir.begin()+half+first, ir.begin()+half+last+1);
    } else {
        Wave displayed, times;
        for (int i = first; i <= last; ++i) {
            displayed.push_back(ir[plan ? (i + n) % n : half + i]);
            times.push_back(i * 1000. / rate);
        }
        result = {{"ImpulseResponse", packed(displayed)}, {"ImpulseTimeMs", packed(times)},
                 {"EstimatedDelayMs", fractional * 1000 / rate}, {"EstimatedDelaySamples", delay},
                 {"PeakImpulseValue", local}, {"SampleRate", rate}, {"WasClipping", clips},
                 {"SourceDescription", request.value("SourceDescription", std::string())},
                 {"EnergyTimeCurveDb", packed(energy(displayed))}, {"Acquired", packed(state_capture ? full_input : input)},
                 {"Reference", packed(full_reference.empty() ? reference : full_reference)},
                 {"PilotShiftPercent", request.value("PilotShiftPercent", J())},
                 {"CrosstalkMode", 0}};
    }
    if (plan) measure_fast(result, input, reference, rate, cfg, *plan, delay);
    else {
        int origin = found >= search ? search : std::max(0, found - before);
        int available = n - origin, peak_here = found - origin;
        int m = 2 * (half / 2), shift = std::clamp(peak_here - m / 2, 0, std::max(0, available - m));
        int use = std::min(available, m), slice_peak = peak_here - shift;
        Wave win = impulse_window(use, slice_peak);
        bool need_group = !rf && !cfg.value("OpenLoop", false);
        Spectrum gate(m), moment(need_group ? m : 0), ref_gate(ap_chirp ? m : 0);
        Spectrum ref_moment(need_group && ap_chirp ? m : 0);
        for (int i = 0; i < use; ++i) {
            int rel = i - slice_peak;
            double val = (ir[origin + shift + i] + linear_dc) * win[i];
            gate[i] = val;
            if (need_group) moment[i] = val * rel;
            if (ap_chirp && half + rel >= 0 && half + rel < n) {
                double ref = ref_ir[half + rel].real() * win[i];
                ref_gate[i] = ref;
                if (need_group) ref_moment[i] = ref * rel;
            }
        }
        transform(gate);
        if (need_group) transform(moment);
        if (ap_chirp) transform(ref_gate);
        if (ap_chirp && need_group) transform(ref_moment);
        Spectrum{}.swap(ref_ir);
        Spectrum linear(m);
        double step = tau * slice_peak / m, lin_bin = static_cast<double>(rate) / m;
        for (int k = 0; k <= m / 2; ++k) {
            int xb = std::clamp(static_cast<int>(std::nearbyint(k * lin_bin / bin)), 0, half);
            if (reference_magnitude[xb] < min_mag || (ap_chirp && std::abs(ref_gate[k]) < 1e-6)) linear[k] = {missing_value, missing_value};
            else {
                Complex correction = state_capture ? linear_correction[k] : Complex(1.);
                linear[k] = ap_chirp ? gate[k] / ref_gate[k] : gate[k] * correction * std::polar(1.0, k * step);
            }
        }
        Wave{}.swap(reference_magnitude);
        auto [env_hz, env_db] = state_capture ? std::pair<Wave, Wave>{} : envelope(reference, rate, start, stop);
        double fitted_level = state_capture ? dbfs(inverse_reference_gain) : ref_db;
        auto excitation = [&](double hz) {
            return env_hz.empty() ? fitted_level : interpolate_log(env_hz, env_db, hz);
        };
        auto gain = [&](double hz) { return 20 * std::log10(linear_magnitude(linear, hz, lin_bin)); };
        double base_hz = std::clamp(1000., start, stop);
        double base_level = gain(base_hz) + excitation(base_hz), cal = calibration(cfg);
        int points = cfg.value("OutputPoints", 200), mode = cfg.value("PhaseMode", 3);
        Wave ordered = log_grid(std::max(10., start), stop, points == 0 ? 1200 : std::clamp(points, 20, 4096));
        Wave phase = phases(linear, ordered, lin_bin, delay, mode);
        J data = J::array();
        for (std::size_t i = 0; i < ordered.size(); ++i) {
            double hz = ordered[i], ex = excitation(hz), g = gain(hz), level = ex + g;
            data.push_back(point(hz, level, g + cal, level - base_level, phase[i], ex, std::isfinite(g)));
        }
        if (rf) {
            rf->points = std::move(data);
            return {};
        }
        result["ResponsePoints"] = std::move(data);
        Wave freq = points ? ordered : (state_capture ? covering_grid(start,stop,m,rate) : grid(start,stop,lin_bin));
        if (points == 0) {
            Wave gains, levels, relatives, dense_phase = phases(linear, freq, lin_bin, delay, mode);
            for (std::size_t i = 0; i < freq.size(); ++i) {
                double g = gain(freq[i]), level = g + excitation(freq[i]);
                gains.push_back(g + cal);
                levels.push_back(level);
                relatives.push_back(level - base_level);
                if (!std::isfinite(g)) dense_phase[i] = missing_value;
            }
            result["MeasuredSpectrum"] = {{"Frequencies", packed(freq)}, {"GainDb", packed(gains)},
                {"LevelDbfs", packed(levels)}, {"RelativeDb", packed(relatives)}, {"PhaseDeg", packed(dense_phase)}};
        }
        if (need_group) {
            Wave gd;
            for (double hz : freq) {
                int k = static_cast<int>(std::nearbyint(hz * m / rate));
                double v = missing_value;
                if (k > 0 && k < m / 2 && std::abs(gate[k]) > 1e-8 && (!ap_chirp || std::abs(ref_gate[k]) > 1e-6)) {
                    // APx divides the ungated-origin time moment by the corrected gated spectrum.
                    double samples = state_capture
                        ? ((moment[k] + delay * 1.0 * gate[k]) / (gate[k] * linear_correction[k])).real()
                        : delay + (moment[k] / gate[k]).real() - (ap_chirp ? (ref_moment[k] / ref_gate[k]).real() : 0.);
                    v = samples * 1000 / rate;
                }
                gd.push_back(v);
            }
            result["GroupDelay"] = trace(freq, gd);
        }
        if (cfg.value("ExtractHarmonics", true))
            measure_harmonics(result, harmonics.empty() ? ir : harmonics, harmonic_peak, planned_length, raw_length,
                              rate, cfg, start, stop, linear, excitation);
        if (offset) {
            if (!xtalk_ir.empty()) {
                int size = good_length(std::max(raw_length >> 3, 1024)), peak_idx = static_cast<int>(xtalk_ir.size()) / 2;
                int used = std::min(size, static_cast<int>(xtalk_ir.size()));
                int cut = std::clamp(peak_idx - size / 2, 0, static_cast<int>(xtalk_ir.size()) - used);
                Spectrum buf(size);
                Wave window = impulse_window(used, peak_idx - cut);
                for (int i = 0; i < used; ++i) buf[i] = xtalk_ir[cut + i] * window[i];
                transform(buf);
                Wave axis, ratios;
                int lo = std::clamp(static_cast<int>(std::floor(std::max(1000., start) / rate * size)), 1, size / 2);
                int hi = std::clamp(static_cast<int>(std::ceil(stop / rate * size)), lo, size / 2);
                for (int k = lo; k <= hi; ++k) {
                    double hz = k * (static_cast<double>(rate) / size);
                    double g = linear_magnitude(linear, hz, lin_bin);
                    axis.push_back(hz);
                    ratios.push_back(std::isfinite(g) && g > 1e-12 ? 20 * std::log10(std::max(std::abs(buf[k]) / g, 1e-15)) : missing_value);
                }
                result["Crosstalk"] = trace(axis, ratios);
            } else {
                int radius = std::abs(offset) / 2;
                if (radius < 2 || 2 * radius >= n) throw std::runtime_error("Invalid staggered crosstalk offset.");
                auto gated = [&](int center) {
                    Wave values;
                    for (int i = -radius; i <= radius; ++i) {
                        double edge = std::max(0.0, 2.0 * std::abs(i) / radius - 1);
                        values.push_back(ir[(center + i + 2 * n) % n] * (.5 + .5 * std::cos(pi * edge)));
                    }
                    return values;
                };
                Wave freq_over;
                for (double hz : ordered) if (hz >= 1000) freq_over.push_back(hz);
                result["Crosstalk"] = leakage_ratio(gated(found), gated(found + offset), freq_over, rate);
            }
            result["CrosstalkMode"] = 3;
        }
    }
    const J &leakage = field(request, "Leakage", null);
    if (!leakage.is_null()) {
        Wave separate = wave(leakage), hz;
        for (const J &p : result.at("ResponsePoints")) hz.push_back(scalar(p.at("FrequencyHz")));
        result["CrosstalkMode"] = cfg.value("CrosstalkMode", 0);
        const Wave &raw_input = trim == 1 ? (state_capture ? full_input : input) : wave(request.at("Recorded"));
        result["Crosstalk"] = leakage_ratio(raw_input, separate, hz, rate);
        for (double &v : separate) v *= trim;
        result["LeakageWaveform"] = packed(separate);
    }
    return result;
}
}

std::array<bx71::ChirpResponse, 2> bx71::analyze_chirp_pair(
    const J &config, int rate, const Wave &reference, Wave primary, Wave secondary)
{
    const double start = config.at("StartFrequencyHz"), stop = config.at("StopFrequencyHz");
    if (config.at("ChirpType") != 1 || !(start > 0 && stop >= start && stop <= rate*.47) ||
        config.value("ExtractHarmonics",true) || config.contains("LogChirpDcPrefixSamples") ||
        (!secondary.empty() && secondary.size() != primary.size()))
        throw std::invalid_argument("Expected paired RF log chirp");
    std::array<ChirpResponse,2> outputs;
    Spectrum shared;
    channel(J::object(),config,rate,nullptr,start,stop,std::move(primary),reference,
            &outputs[0],secondary.empty() ? nullptr : &shared);
    if (!secondary.empty()) {
        checkpoint();
        channel(J::object(),config,rate,nullptr,start,stop,std::move(secondary),reference,&outputs[1],&shared);
    }
    return outputs;
}

J fw_measure(const J &request) {
    const J &config = request.at("Config");
    int rate = request.at("SampleRate").get<int>();
    if (rate < 1000 || rate > 768000) throw std::runtime_error("Invalid sweep sample rate.");
    int type = config.value("ChirpType", 0);
    if (type < 0 || type > 2) throw std::runtime_error("Unknown Chirp type.");
    FastPlan plan;
    double start = config.value("StartFrequencyHz", 20.), stop = config.value("StopFrequencyHz", 20000.);
    if (type == 2) {
        plan = fast_plan(config, rate);
        auto [lo, hi] = std::minmax_element(plan.hz.begin(), plan.hz.end());
        start = *lo;
        stop = *hi;
    }
    if (!(start > 0 && stop >= start && stop <= rate * .47))
        throw std::runtime_error("The sweep band is invalid at the selected sample rate.");
    J reply = J::object();
    auto analyze = [&](const J &data) {
        return channel(data, config, rate, type == 2 ? &plan : nullptr, start, stop,
                       wave(data.at("Recorded")), wave(data.at("Reference")));
    };
    reply["Primary"] = analyze(request.at("Primary"));
    reply["Secondary"] = nullptr;
    reply["SecondaryWarning"] = nullptr;
    const J null;
    const J &second = field(request, "Secondary", null);
    if (!second.is_null()) {
        try {
            reply["Secondary"] = analyze(second);
        } catch (const InvalidSignal &e) {
            if (request.value("RequireSecondary", false)) throw;
            reply["SecondaryWarning"] = e.what();
        }
    }
    const J &prefix = field(config, "LogChirpDcPrefixSamples", null);
    if (!prefix.is_null()) reply["LogChirpDcPrefixSamples"] = prefix;
    J settings = request.value("Presentation", J());
    reply["Presentation"] = nullptr;
    if (!settings.is_null()) {
        settings["GainCalibrationDb"] = calibration(config);
        reply["Settings"] = std::move(settings);
        reply["Presentation"] = fw_present(reply);
        reply.erase("Settings");
    }
    return reply;
}
