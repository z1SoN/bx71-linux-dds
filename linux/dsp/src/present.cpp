#include "measure_math.hpp"
#include <set>
#include <sstream>

using namespace sweep_dsp;

namespace {
struct Trace {
    Wave x, y;
    J wire() const { return x.empty() ? J(nullptr) : trace(x, y); }
};

Trace unpack(const J &obj) { return {wave(obj.at("X")), wave(obj.at("Y"))}; }

Trace read_result(const J &result, const char *spectrum_field, const char *point_field) {
    if (result.is_null()) return {};
    const J null;
    const J &data = field(result, "MeasuredSpectrum", null);
    if (!data.is_null()) return {wave(data.at("Frequencies")), wave(data.at(spectrum_field))};
    Trace out;
    for (const J &point : result.at("ResponsePoints")) {
        out.x.push_back(scalar(point.at("FrequencyHz")));
        out.y.push_back(point.value("IsValid", true) ? scalar(point.value(point_field, J())) : missing_value);
    }
    return out;
}

Trace ordered(const Trace &input, bool finite_only) {
    std::vector<std::pair<double, double>> values;
    for (std::size_t i = 0; i < input.x.size(); ++i)
        if (finite_only ? std::isfinite(input.y[i]) : input.x[i] > 0)
            values.emplace_back(input.x[i], input.y[i]);
    std::stable_sort(values.begin(), values.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    Trace out;
    for (auto [x, y] : values) {
        out.x.push_back(x);
        out.y.push_back(y);
    }
    return out;
}

Trace fit_phase(Trace input, const J &settings) {
    double lo = scalar(settings.value("ExcessMinHz", J()));
    double hi = scalar(settings.value("ExcessMaxHz", J()));
    if (std::isnan(lo)) lo = 0;
    if (std::isnan(hi)) hi = std::numeric_limits<double>::infinity();
    std::vector<std::size_t> fit;
    double sx = 0, sy = 0;
    for (std::size_t i = 0; i < input.x.size(); ++i)
        if (std::isfinite(input.y[i]) && input.x[i] >= lo && input.x[i] <= hi) {
            fit.push_back(i);
            sx += input.x[i];
            sy += input.y[i];
        }
    if (fit.size() < 2) return {};
    double mx = sx / fit.size(), my = sy / fit.size(), xx = 0, xy = 0;
    for (auto i : fit) {
        double x = input.x[i] - mx;
        xx += x * x;
        xy += x * (input.y[i] - my);
    }
    if (xx == 0) return {};
    for (std::size_t i = 0; i < input.x.size(); ++i)
        input.y[i] -= my + (xy / xx) * (input.x[i] - mx);
    return input;
}

J phase_pair(int mode, const Trace &left, const Trace &right, const J &settings) {
    J a, b;
    if (!settings.value("OpenLoop", false)) {
        if (mode == 2) {
            a = left.wire();
            b = right.wire();
        } else if (mode == 1) {
            Trace l = left, r = right;
            for (auto &v : l.y) v = chirp_wrapped(v);
            for (auto &v : r.y) v = chirp_wrapped(v);
            a = l.wire();
            b = r.wire();
        } else if (mode == 3) {
            if (!left.x.empty()) a = trace(left.x, Wave(left.x.size()));
            Trace delta;
            for (std::size_t i = 0, j = 0; i < left.x.size() && j < right.x.size();) {
                if (left.x[i] < right.x[j]) ++i;
                else if (left.x[i] > right.x[j]) ++j;
                else {
                    delta.x.push_back(left.x[i]);
                    delta.y.push_back(right.y[j++] - left.y[i++]);
                }
            }
            // APx Difference chooses the starting turn once, then preserves
            // the complete slope, including any subsequent turns.
            if (!delta.y.empty() && std::abs(delta.y.front()) > 180.) {
                const double offset = std::copysign(360., delta.y.front());
                for (double &phase : delta.y) phase -= offset;
            }
            b = delta.wire();
        } else {
            a = fit_phase(left, settings).wire();
            b = fit_phase(right, settings).wire();
        }
    }
    return J{{"Channel1", a}, {"Channel2", b}, {"Mode", mode}};
}

J correlation(const Wave &reference, const Wave &recording, int rate) {
    int len = static_cast<int>(reference.size() + recording.size() - 1);
    if (reference.empty() || recording.empty() || rate < 1)
        throw std::runtime_error("Missing sweep data.");
    int n = power_two(len);
    Spectrum ref = spectrum(reference, n), rec = spectrum(recording, n);
    double xx = 0, yy = 0;
    for (double v : reference) xx += v * v;
    for (double v : recording) yy += v * v;
    transform(ref);
    transform(rec);
    for (int i = 0; i < n; ++i) rec[i] *= std::conj(ref[i]);
    transform(rec, true);
    Wave time(len), values(len);
    double scale = std::sqrt(xx * yy);
    for (int i = 0; i < len; ++i) {
        int lag = i - static_cast<int>(reference.size()) + 1;
        time[i] = 1000.0 * lag / rate;
        values[i] = scale > 0 ? std::clamp(rec[(lag + n) % n].real() / scale, -1.0, 1.0) : missing_value;
    }
    return trace(time, values);
}

J deviation(const Trace &level, const J &settings) {
    auto data = ordered(level, false);
    if (data.x.size() < 2) return nullptr;
    double lo = std::max(settings.value("MinHz", 20.0), data.x.front());
    double hi = std::min(settings.value("MaxHz", 20000.0), data.x.back());
    if (lo >= hi) return nullptr;
    Wave values{interpolate_log(data.x, data.y, lo), interpolate_log(data.x, data.y, hi)};
    for (std::size_t i = 0; i < data.x.size(); ++i)
        if (data.x[i] > lo && data.x[i] < hi) values.push_back(data.y[i]);
    values.erase(std::remove_if(values.begin(), values.end(), [](double v) { return !std::isfinite(v); }), values.end());
    if (values.size() < 2) return nullptr;
    const auto [minimum, maximum] = std::minmax_element(values.begin(), values.end());
    return trace({1}, {(*maximum - *minimum) / 2});
}

std::set<int> orders(const J &settings) {
    if (!settings.value("Sum", false)) return {settings.value("Order", 2)};
    std::string list = settings.value("Orders", std::string("2,3"));
    for (char &c : list) if (c == ',' || c == ';') c = ' ';
    std::istringstream input(list);
    std::set<int> result;
    for (std::string word; input >> word;) {
        try {
            std::size_t end;
            int order = std::stoi(word, &end);
            if (end != word.size() || order < 2 || order > 20) return {};
            result.insert(order);
        } catch (const std::exception &) {
            return {};
        }
    }
    return result;
}

J distortion(const Trace &fundamental, const J &products, const J &settings, bool ratio) {
    if (products.is_null()) return nullptr;
    const Trace reference = ordered(fundamental, true);
    if (reference.x.empty()) return nullptr;
    std::vector<std::pair<int, Trace>> items;
    for (int order : orders(settings)) {
        std::string key = std::to_string(order);
        if (!products.contains(key)) return nullptr;
        items.emplace_back(order, unpack(products.at(key)));
    }
    if (items.empty()) return nullptr;
    Wave axis = items.front().second.x, values(axis.size(), missing_value);
    for (const auto &item : items)
        if (item.second.x != axis || item.second.y.size() != axis.size()) return nullptr;
    bool normalized = settings.value("Normalized", false), iec = settings.value("Iec", false);
    int last = -1;
    for (std::size_t i = 0; i < axis.size(); ++i) {
        double power = 0;
        bool any = false;
        for (const auto &[order, data] : items) {
            double db = data.y[i];
            if (!std::isfinite(db)) continue;
            if (ratio) {
                double hz = axis[i] * (normalized ? order : 1);
                if (normalized && (hz < reference.x.front() || hz > reference.x.back())) continue;
                db -= interpolate_log(reference.x, reference.y, hz);
            }
            power += std::pow(10.0, db / 10);
            any = true;
        }
        if (any) {
            values[i] = ratio ? 100 * std::sqrt(iec ? power / (1 + power) : power) : 10 * std::log10(power);
            if (std::isfinite(values[i])) last = static_cast<int>(i);
        }
    }
    if (last < 0) return nullptr;
    axis.resize(last + 1);
    values.resize(last + 1);
    return trace(axis, values);
}

J derive(const J &result, const J &settings) {
    J traces = J::object();
    auto dev = settings.value("Deviation", J()), pl = settings.value("ProductLevel", J());
    auto pr = settings.value("ProductRatio", J());
    if (dev.is_null() || pl.is_null() || pr.is_null()) return traces;
    Trace level = read_result(result, "LevelDbfs", "Ch1LevelDbfs");
    if (result.contains("Acquired") && !result.at("Acquired").is_null() &&
        result.contains("Reference") && !result.at("Reference").is_null()) {
        const Wave input = wave(result.at("Acquired")), reference = wave(result.at("Reference"));
        if (input.size() >= 2 && !reference.empty())
            traces["Cross Correlation"] = correlation(reference, input, result.at("SampleRate").get<int>());
    }
    const J null;
    const J &products = field(result, "ProductLevels", null);
    auto add = [&](const char *name, const J &data) {
        if (!data.is_null()) traces[name] = data;
    };
    add("Deviation", deviation(level, dev));
    add("Distortion Product Level", distortion(level, products, pl, false));
    add("Distortion Product Ratio", distortion(level, products, pr, true));
    return traces;
}
}

J fw_present(const J &request) {
    const J &primary = request.at("Primary"), &settings = request.at("Settings");
    const J null;
    const J &secondary = field(request, "Secondary", null);
    Trace left = read_result(primary, "PhaseDeg", "MeasuredPhaseDeg");
    Trace right = read_result(secondary, "PhaseDeg", "MeasuredPhaseDeg");
    if (settings.value("SelectedRight", false)) std::swap(left, right);
    constexpr const char *mode_keys[] = {"IrPeakAligned", "Wrapped", "Unwrapped", "RelativeToCh1", "Excess"};
    J phases = J::object();
    for (int i = 0; i < 5; ++i) phases[mode_keys[i]] = phase_pair(i, left, right, settings);
    Wave excitation;
    const J &spec = field(primary, "MeasuredSpectrum", null);
    if (!spec.is_null()) {
        excitation = wave(spec.at("LevelDbfs"));
        const Wave gain = wave(spec.at("GainDb"));
        double calibration = settings.value("GainCalibrationDb", 0.0);
        for (std::size_t i = 0; i < excitation.size(); ++i) excitation[i] += calibration - gain.at(i);
    } else {
        for (const auto &point : primary.at("ResponsePoints"))
            excitation.push_back(scalar(point.value("ExcitationToneDbfs", J())));
    }
    return {{"Phases", phases}, {"PrimaryDerived", derive(primary, settings)},
        {"SecondaryDerived", secondary.is_null() ? J(nullptr) : derive(secondary, settings)},
        {"PrimaryExcitationDbfs", packed(excitation)}, {"Settings", settings}};
}
