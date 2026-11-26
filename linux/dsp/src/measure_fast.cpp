#include "measure_math.hpp"
#include <numeric>

using namespace sweep_dsp;

namespace {
struct Slice { int start, count; };

int take(double value, double &fraction) {
    int whole = static_cast<int>(value);
    fraction += value - whole;
    int carry = static_cast<int>(fraction);
    fraction -= carry;
    return whole + carry;
}

std::vector<Slice> slices(const FastPlan &plan, int rate, int length, const J &options, bool distortion) {
    std::vector<Slice> result;
    double elapsed = 0, fractional_length = 0;
    int cursor = 0;
    for (std::size_t i = 0; i < plan.hz.size(); ++i) {
        double ramp = plan.transition[i] / (i == 0 ? 2 : 1);
        double hz = plan.hz[i];
        int begin = cursor + static_cast<int>(std::ceil((ramp + plan.discard[i]) * rate));
        cursor += take(ramp * rate, elapsed);
        int count;
        if (distortion) {
            double resolution = std::max(10 * (rate / hz), 10 / (.5 - hz / rate));
            int available = static_cast<int>(plan.measure[i] * rate + .5);
            double base = std::min(static_cast<double>(available), std::floor(resolution + .5));
            double initial = std::max(options.value("MeasureMs", 10.0) / 1000, options.value("MeasureCycles", 10.0) / hz);
            count = static_cast<int>(base * std::max(1., plan.measure[i] / initial));
            begin = cursor + static_cast<int>(rate * (plan.discard[i] + plan.measure[i]) * .95) - count;
        } else count = take(plan.measure[i] * rate, fractional_length);
        cursor += take((plan.discard[i] + plan.measure[i]) * rate, elapsed);
        result.push_back({std::clamp(begin, 0, length - 7), count});
    }
    return result;
}

int onset(const Wave &data) {
    double peak = 0;
    for (double v : data) peak = std::max(peak, std::abs(v));
    auto first = std::find_if(data.begin(), data.end(), [&](double v) { return std::abs(v) > peak * .001; });
    return first == data.end() ? 0 : static_cast<int>(first - data.begin());
}

struct Tone { double peak, db, phase, ac; };

Tone lock_in(const double *samples, int n, double hz, int rate) {
    double sum = 0, squares = 0, weighted_sum = 0, weight_sum = 0;
    double step = tau / n, omega = tau * hz / rate;
    for (int i = 0; i < n; ++i) {
        double w = .5 - .5 * std::cos(step * i), x = samples[i];
        sum += x;
        squares += x * x;
        weighted_sum += w * x;
        weight_sum += w;
    }
    double mean = weighted_sum / weight_sum;
    double real = 0, imag = 0;
    for (int i = 0; i < n; ++i) {
        double x = (samples[i] - mean) * (.5 - .5 * std::cos(step * i));
        double a = omega * i;
        real += x * std::cos(a);
        imag -= x * std::sin(a);
    }
    double peak = std::hypot(real, imag) * 2 / weight_sum;
    double ac = std::max(0., squares / n - (sum / n) * (sum / n));
    return {peak, peak > 1e-9 ? 20 * std::log10(peak) : -180., std::atan2(imag, real) * (180 / pi), ac};
}

double notch(int k, double fundamental) {
    if (fundamental <= 0 || k < std::ceil(fundamental * .5) || k > std::floor(fundamental * 2)) return 1;
    if (std::abs(k - std::nearbyint(fundamental)) <= 3) return 0;
    double rel = k / fundamental, w = rel * tau, s = -rel * rel * tau * tau;
    double gain = std::pow(std::abs(s + 39.47860224), 3)
        / std::hypot(s + 19.5226, -1.4414 * w) / std::hypot(s + 79.8613, -2.9152 * w)
        / std::hypot(s + 39.4855, -5.65 * w);
    return gain * gain;
}

struct Distortion { double thd, thdn, level; Wave products; };

Distortion read_distortion(const double *samples, int n, double hz, int rate) {
    if (n < 16) throw std::runtime_error("Fast Sweep distortion needs at least 16 samples.");
    const double target = hz / rate * n;
    int count = n / 2 + 1, center = std::min(count - 1, static_cast<int>(std::nearbyint(target)));
    constexpr int width = 3;
    Wave window(n);
    double energy = 0, window_sum = 0;
    for (int i = 0; i < n; ++i) {
        window[i] = .5 + .5 * std::cos(i * (tau / n) - pi);
        energy += window[i] * window[i];
        window_sum += window[i];
    }
    double normalization = std::sqrt(2. / (n * energy));
    Spectrum shape = spectrum(window, n);
    transform(shape);
    auto capture = [&](const double *signal) {
        Spectrum fft(n);
        for (int i = 0; i < n; ++i) fft[i] = signal[i] * (window[i] * normalization);
        transform(fft);
        double dc = fft[0].real();
        fft[0] = 0;
        for (int k = 1; k < std::min(count, width); ++k) fft[k] -= dc * shape[k] / window_sum;
        Wave power(count);
        for (int k = 0; k < count; ++k) power[k] = std::norm(fft[k]) * (k == 0 || k == n / 2 ? .5 : 1);
        return std::make_pair(std::move(fft), std::move(power));
    };
    auto band = [&](const Wave &power, int k) {
        double sum = 0;
        for (int i = std::max(1, k - width); i <= std::min(count - 1, k + width); ++i) sum += power[i];
        return sum;
    };
    auto [fft, power] = capture(samples);
    int peak = static_cast<int>(std::max_element(power.begin(), power.end()) - power.begin());
    Wave masked = power;
    std::fill(masked.begin(), masked.begin() + std::min(width + 1, count), 0.);
    for (int order = 1; order <= (peak > width ? 20 : 1); ++order) {
        int first = std::max(0, order * peak - width);
        if (first >= count) break;
        std::fill(masked.begin() + first, masked.begin() + std::min(count, first + 2 * width + 1), 0.);
    }
    double noise = 0;
    for (int i = 0; i < count; ++i) noise += masked[i] * i / (count - 1);
    bool valid = std::sqrt(noise) / std::sqrt(2 * band(power, peak)) <= .25;
    int radius = std::min({width, center, count - 1 - center});
    double moment = 0, mass = 0;
    for (int i = center - radius; i <= center + radius; ++i) {
        moment += i * power[i];
        mass += power[i];
    }
    double centroid = moment / mass;
    double amplitude = std::sqrt(2 * band(power, center));
    Wave residual(samples, samples + n);
    if (std::isfinite(centroid) && centroid >= 0 && centroid < count) {
        int k = static_cast<int>(centroid);
        double phase = std::arg(fft[k]) + pi / 2 - pi * (centroid - k), step = target * tau / n;
        for (int i = 0; i < n; ++i, phase += step) residual[i] -= amplitude * std::sin(phase);
    }
    auto remaining = capture(residual.data()).second;
    Wave harmonic(199);
    double harmonic_power = 0;
    for (int order = 2; order <= 200; ++order) {
        int k = static_cast<int>(std::nearbyint(order * target));
        if (k >= count) break;
        double p = band(remaining, k);
        harmonic[order - 2] = std::sqrt(2 * p);
        harmonic_power += p;
    }
    double residue = 0;
    for (int k = 0; k < count; ++k) residue += remaining[k] * notch(k, target);
    double rms = std::sqrt(2 * std::accumulate(power.begin(), power.end(), 0.));
    double level = std::sqrt(2 * residue);
    return {valid ? std::sqrt(2 * harmonic_power) / rms : missing_value, valid ? level / rms : missing_value, level, std::move(harmonic)};
}

J with_ratio(J point, double ratio, bool valid) {
    point["IsValid"] = valid;
    point["Ch1ThdNPercent"] = number(100 * ratio);
    point["Ch1ThdNDb"] = number(20 * std::log10(ratio));
    return point;
}
}

void measure_fast(J &result, const Wave &input, const Wave &reference, int rate, const J &cfg,
    const FastPlan &plan, int delay) {
    const J &options = cfg.at("FastSweep");
    J base_config = cfg;
    base_config["Channels"]["EqMode"] = 0;
    Wave nominal = excitation(base_config, rate, cfg.value("LevelDbfs", -6.0));
    int length = static_cast<int>(nominal.size()), origin = onset(reference) - onset(nominal);
    auto steady = slices(plan, rate, length, options, false);
    bool measure_thdn = options.value("MeasureThdn", false), extract_harm = cfg.value("ExtractHarmonics", true);
    auto distortion = measure_thdn ? slices(plan, rate, length, options, true) : std::vector<Slice>{};
    J points = J::array(), thd = J::array(), thdn = J::array();
    std::vector<std::pair<double, double>> base;
    std::vector<Wave> products(19, Wave(steady.size(), missing_value));
    double previous = missing_value, cal = calibration(cfg);
    const int mode = cfg.value("PhaseMode", 3);
    for (std::size_t i = 0; i < steady.size(); ++i) {
        checkpoint();
        const auto [start, count] = steady[i];
        int r = origin + start, y = r + delay;
        if (r < 0 || y < 0 || count < 64 || r + count > static_cast<int>(reference.size()) || y + count > static_cast<int>(input.size()))
            throw std::runtime_error("Fast Sweep requires a complete acquisition for each selected tone.");
        double hz = plan.hz[i];
        Tone ref = lock_in(reference.data() + r, count, hz, rate);
        Tone out = lock_in(input.data() + y, count, hz, rate);
        if (ref.ac <= 0 || ref.peak < .8 * std::sqrt(2 * ref.ac))
            throw std::runtime_error("Reference waveform does not match the Fast Sweep schedule.");
        bool valid = out.db > -150;
        double residual = angle(out.phase - ref.phase);
        if (std::isfinite(previous)) residual = previous + angle(residual - previous);
        if (valid) previous = residual;
        double phase = residual - (mode == 0 ? 0 : 360.0 * hz * delay / rate);
        if (mode <= 1) phase = angle(phase);
        if (valid) base.emplace_back(hz, out.db);
        J p = point(hz, out.db, out.db - ref.db + cal, 0, phase, ref.db, valid);
        points.push_back(p);
        if (extract_harm || measure_thdn) {
            Distortion reading = read_distortion(input.data() + y, count, hz, rate);
            if (measure_thdn) {
                const auto [offset, size] = distortion[i];
                int begin = std::clamp(origin + offset + delay, 0, static_cast<int>(input.size()) - 7);
                int available = std::min(size, static_cast<int>(input.size()) - begin);
                Wave pad(size);
                std::copy_n(input.begin() + begin, available, pad.begin());
                Distortion residual = read_distortion(pad.data(), size, hz, rate);
                J x = with_ratio(p, residual.thdn, valid && std::isfinite(residual.thdn));
                x["Ch1LevelDbfs"] = number(20 * std::log10(residual.level));
                thdn.push_back(std::move(x));
                if (std::accumulate(residual.products.begin(), residual.products.end(), 0.) <
                    std::accumulate(reading.products.begin(), reading.products.end(), 0.))
                    reading = std::move(residual);
            }
            bool valid_harm = valid && 2 * hz < rate * .5 && std::isfinite(reading.thd);
            thd.push_back(with_ratio(p, valid_harm ? reading.thd : missing_value, valid_harm));
            if (extract_harm && valid_harm)
                for (int k = 2; k <= 20 && k * hz < rate * .5; ++k)
                    products[k - 2][i] = 20 * std::log10(reading.products[k - 2]);
        }
    }
    std::stable_sort(base.begin(), base.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    Wave x, y;
    for (auto [hz, db] : base) { x.push_back(hz); y.push_back(db); }
    double baseline = interpolate_log(x, y, 1000);
    for (J &point : points) point["Ch1RelativeDb"] = point["Ch2RelativeDb"] =
        number(scalar(point.at("Ch1LevelDbfs")) - baseline);
    result["ResponsePoints"] = std::move(points);
    result["ThdVsFreqPoints"] = std::move(thd);
    result["FastThdnPoints"] = std::move(thdn);
    if (extract_harm) {
        J traces = J::object();
        for (int i = 0; i < 19; ++i)
            if (std::any_of(products[i].begin(), products[i].end(), [](double v) { return std::isfinite(v); }))
                traces[std::to_string(i + 2)] = trace(plan.hz, products[i]);
        result["ProductLevels"] = std::move(traces);
    }
}
