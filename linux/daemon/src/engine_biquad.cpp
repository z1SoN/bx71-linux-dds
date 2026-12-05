/* ============================================================================
 * engine_biquad.cpp — TDM 64-bit FP64 Biquad IIR filter request handler
 *                     (apx_notch / butter_hp4 / butter_lp8 / custom sections).
 * ============================================================================ */

#include "bx71_engine_internal.hpp"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace bx71 {

std::string Engine::handle_biquad_filter(const std::string &json_body)
{
    if (!hw_) {
        return detail::format_error("Hardware handle closed");
    }
    J req = json_body.empty() ? J::object() : J::parse(json_body);

    const std::string action = req.value("Action", std::string("process"));
    const uint32_t slot_id = static_cast<uint32_t>(req.value("Slot", 0));
    const uint32_t num_slots = static_cast<uint32_t>(req.value("NumSlots", 1));
    if (action == "reset") {
        if (bx71_hw_biquad_reset(hw_, slot_id, num_slots) != 0) {
            return detail::format_error(bx71_hw_last_error(hw_));
        }
        return J{{"Ok", true},
                 {"Action", "reset"},
                 {"FirstSlot", slot_id},
                 {"NumSlots", num_slots}}
            .dump();
    }

    const double fs = req.value("SampleRateHz", 48000.0);
    const std::string preset = req.value("Preset", std::string(""));
    const bool reset_state = req.value("ResetState", true);
    static const double kPi = 3.1415926535897932384626433832795;

    std::vector<bx71_biquad_section_t> secs;
    double overall_gain = req.value("Gain", 1.0);
    const bool should_load = !preset.empty() || req.contains("Sections");

    if (preset == "apx_notch") {
        const double center = std::clamp(req.value("CenterHz", 1000.0), 5.0, fs * 0.495);
        using C = std::complex<double>;
        const double w = std::tan(kPi * center / fs);
        const double edge = std::tan(kPi * center / (2.0 * fs));
        const double bw = w * w / edge - edge;
        const double ripple = std::pow(10.0, 0.01 / 10.0);
        const double mu = std::asinh(1.0 / std::sqrt(ripple - 1.0)) / 3.0;
        const C cp(-std::sinh(mu) / 2.0, std::cos(kPi / 6.0) * std::cosh(mu));
        const C mid = bw / (2.0 * cp);
        const C off = std::sqrt(mid * mid - w * w);
        const C rmid = -bw / (2.0 * std::sinh(mu));
        const C roff = std::sqrt(rmid * rmid - w * w);
        const double b1 = -2.0 * std::cos(2.0 * kPi * center / fs);
        auto map_z = [](C s) { return (1.0 + s) / (1.0 - s); };
        auto mk = [&](C f, C s) {
            const C p = map_z(f);
            const C q = map_z(s);
            const double a1 = -(p + q).real();
            const double a2 = (p * q).real();
            const double g = (1.0 + a1 + a2) / (2.0 + b1);
            return bx71_biquad_section_t{g, g * b1, g, a1, a2};
        };
        overall_gain = std::sqrt(std::sqrt(ripple));
        const C hi = mid + off;
        const C lo = mid - off;
        secs = {mk(hi, std::conj(hi)), mk(lo, std::conj(lo)), mk(rmid + roff, rmid - roff)};
    } else if (preset == "butter_hp4" || preset == "butter_lp8") {
        const bool high = (preset == "butter_hp4");
        const int order = high ? 4 : 8;
        const double fc =
            std::clamp(req.value("CutoffHz", high ? 20.0 : 20000.0), 1.0, fs * 0.495);
        const double k = std::tan(kPi * fc / fs);
        const double kk = k * k;
        overall_gain = 1.0;
        for (int s = 0; s < order / 2; ++s) {
            const double iq = 2.0 * std::cos((2 * s + 1) * kPi / (2 * order));
            const double norm = 1.0 / (1.0 + iq * k + kk);
            const double b = high ? norm : kk * norm;
            secs.push_back(
                {b, (high ? -2.0 : 2.0) * b, b, 2.0 * (kk - 1.0) * norm, (1.0 - iq * k + kk) * norm});
        }
    } else if (req.contains("Sections") && req["Sections"].is_array()) {
        for (const auto &row : req["Sections"]) {
            if (!row.is_array() || row.size() != 5) {
                throw std::invalid_argument("Each Biquad section must be [b0, b1, b2, a1, a2]");
            }
            secs.push_back({row[0].get<double>(), row[1].get<double>(), row[2].get<double>(),
                            row[3].get<double>(), row[4].get<double>()});
        }
    }

    if (should_load) {
        if (bx71_hw_biquad_load(hw_, slot_id, secs.empty() ? nullptr : secs.data(),
                                static_cast<uint32_t>(secs.size()), overall_gain,
                                reset_state ? 1 : 0) != 0) {
            return detail::format_error(bx71_hw_last_error(hw_));
        }
    }

    if (action == "load" || !req.contains("Samples")) {
        return J{{"Ok", true},
                 {"Action", "load"},
                 {"Slot", slot_id},
                 {"SectionsLoaded", secs.size()},
                 {"Gain", overall_gain}}
            .dump();
    }

    Wave in_samples;
    if (req["Samples"].is_string()) {
        in_samples = wave(req["Samples"]);
    } else if (req["Samples"].is_array()) {
        in_samples.reserve(req["Samples"].size());
        for (const auto &v : req["Samples"]) in_samples.push_back(v.get<double>());
    } else {
        throw std::invalid_argument("Samples must be a binary64 Base64 string or double array");
    }
    if (in_samples.empty() || (in_samples.size() % num_slots) != 0) {
        throw std::invalid_argument("Samples length must be a positive multiple of NumSlots");
    }

    const uint32_t per_slot = static_cast<uint32_t>(in_samples.size() / num_slots);
    Wave out_samples(in_samples.size(), 0.0);

    const uint64_t t0 = detail::now_us();
    const int rc = bx71_hw_biquad_process_tdm(hw_, slot_id, num_slots, in_samples.data(),
                                              out_samples.data(), per_slot);
    const double elapsed_ms = static_cast<double>(detail::now_us() - t0) / 1000.0;
    if (rc != 0) {
        return detail::format_error(bx71_hw_last_error(hw_));
    }

    const bool hw_accel = false;
    char msg[180];
    std::snprintf(msg, sizeof(msg), "biquad slots=%u..%u n=%u elapsed=%.3fms backend=%s",
                  slot_id, slot_id + num_slots - 1u, per_slot, elapsed_ms,
                  "CPU-FP64");
    record_trace("FILTER", msg,
                 J{{"Ip", "biquad"},
                   {"Slots", num_slots},
                   {"SamplesPerSlot", per_slot},
                   {"ElapsedMs", elapsed_ms},
                   {"Hardware", hw_accel}}
                     .dump());

    double sum_sq = 0.0;
    for (double v : out_samples) sum_sq += v * v;
    const double rms = std::sqrt(sum_sq / static_cast<double>(out_samples.size()));

    return J{{"Ok", true},
             {"FirstSlot", slot_id},
             {"NumSlots", num_slots},
             {"SamplesPerSlot", per_slot},
             {"ElapsedMs", elapsed_ms},
             {"HardwareAccelerated", hw_accel},
             {"OutputRms", rms},
             {"OutputBase64", packed(out_samples)}}
        .dump();
}

} // namespace bx71
