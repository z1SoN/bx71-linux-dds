/* ============================================================================
 * engine_rf.cpp — Asynchronous RF sweep job runner, progress snapshots,
 *                 routed 2x2 measurements, and input calibration compensation.
 * ============================================================================ */

#include "../../dsp/src/response_math.hpp"
#include "bx71_engine_internal.hpp"
#include "rf_measure.hpp"

#include <chrono>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace bx71 {

struct Engine::AsyncRfProgress {
    std::mutex mutex;
    const uint64_t started = detail::now_ms();
    uint64_t stage_started = started;
    uint64_t ended = 0;
    size_t total = 0;
    J stage = {{"Phase", "queued"},
               {"BandStartHz", nullptr},
               {"BandStopHz", nullptr},
               {"SampleRateHz", nullptr},
               {"RecordSamples", 0},
               {"RecordSeconds", 0.0}};
    std::vector<J> rows;

    RfProgress callbacks()
    {
        RfProgress progress;
        progress.total = [this](size_t count) {
            std::lock_guard<std::mutex> lock(mutex);
            total = count;
            rows.reserve(count);
        };
        progress.stage = [this](const char *phase, const RfBand &b, size_t count, double frequency) {
            J next = {{"Phase", phase},
                      {"BandStartHz", b.start},
                      {"BandStopHz", b.stop},
                      {"SampleRateHz", b.rate},
                      {"RecordSamples", count},
                      {"RecordSeconds", count / b.rate}};
            if (frequency > 0.0) {
                next["FrequencyHz"] = frequency;
            }
            std::lock_guard<std::mutex> lock(mutex);
            stage = std::move(next);
            stage_started = detail::now_ms();
        };
        progress.point = [this](const J &point) {
            std::lock_guard<std::mutex> lock(mutex);
            rows.push_back(point);
        };
        return progress;
    }

    void finish()
    {
        std::lock_guard<std::mutex> lock(mutex);
        ended = detail::now_ms();
    }

    void snapshot(J &out, const J &request)
    {
        const J cursor = request.value("SincePoint", J(0));
        std::lock_guard<std::mutex> lock(mutex);
        if (!cursor.is_number_integer() || cursor < 0 || cursor > rows.size()) {
            throw std::invalid_argument("SincePoint must address an available point in this job");
        }
        const uint64_t now = ended ? ended : detail::now_ms();
        J progress = stage;
        const bool running = out.at("State") == "running";
        if (!running) {
            progress["Phase"] = out.at("State");
        }
        progress["ElapsedSeconds"] = (now - started) / 1000.0;
        progress["StageElapsedSeconds"] = running ? (now - stage_started) / 1000.0 : 0.0;
        progress["CompletedPoints"] = rows.size();
        progress["TotalPoints"] = total;
        out["Progress"] = std::move(progress);
        out["NextPoint"] = rows.size();
        if (running || request.contains("SincePoint")) {
            auto &delta = out["Points"] = J::array();
            for (size_t i = cursor.get<size_t>(); i < rows.size(); ++i) {
                delta.push_back(rows[i]);
            }
        }
    }
};

std::string Engine::handle_rf_job(const std::string &op, const std::string &body)
{
    std::lock_guard<std::mutex> guard(rf_request_mutex_);
    J req = J::parse(body);

    if (op == "rf_begin") {
        if (rf_task_.valid() &&
            rf_task_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
            throw std::runtime_error("A measurement is already running");
        }
        if (rf_task_.valid()) {
            rf_reply_ = rf_task_.get();
        }
        auto state = std::make_shared<AsyncRfProgress>();
        rf_cancel_.store(false);
        rf_task_ = std::async(std::launch::async, [this, body, state] {
            detail::set_async_rf_worker(true);
            std::string reply;
            try {
                reply = handle_rf_measure(body, state->callbacks());
            } catch (const std::exception &e) {
                record_trace("ERROR", e.what());
                reply = detail::format_error(e.what());
            }
            state->finish();
            return reply;
        });
        rf_progress_ = std::move(state);
        rf_reply_.clear();
        return J{{"JobId", ++rf_id_}, {"State", "running"}}.dump();
    }

    if (!rf_id_ || req.at("JobId") != rf_id_) {
        throw std::invalid_argument("Unknown measurement job");
    }
    if (rf_task_.valid() &&
        rf_task_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        rf_reply_ = rf_task_.get();
    }
    if (op == "rf_cancel" && rf_task_.valid()) {
        rf_cancel_.store(true);
    }

    J out = {{"JobId", rf_id_}};
    if (rf_task_.valid()) {
        out["State"] = "running";
    } else if (rf_reply_.rfind("!BX71ERROR\n", 0) == 0) {
        out["State"] = rf_cancel_.load() ? "cancelled" : "error";
        out["Error"] = rf_reply_.substr(11);
    } else {
        out["State"] = "done";
        if (op == "rf_poll") {
            out["Result"] = J::parse(rf_reply_);
        }
    }
    if (op == "rf_poll") {
        rf_progress_->snapshot(out, req);
    }
    return out.dump();
}

std::string Engine::handle_rf_measure(const std::string &json_body, const RfProgress &progress)
{
    J req = J::parse(json_body);
    std::lock_guard<std::mutex> job_lk(job_mutex_);
    std::unique_lock<std::mutex> exclusive(dds_mutex_);
    begin_job("rf_measure");
    try {
        checkpoint();
        bx71_io_t io{};
        const bool external = !bx71_hw_io_get(hw_, &io) && io.external;
        if (external && req.value("Dut", "direct") != "direct") {
            throw std::invalid_argument("Digital DUT unavailable on external ADC");
        }

        const bool routed = req.contains("Routing");
        const auto rt = req.value("Routing", J::object());
        const bool matrix = rt.value("Matrix", false);
        const int rx = rt.value("Reference", matrix ? 0 : 1);
        const int ry = rt.value("Response", matrix ? 0 : 2);
        // 独立扫频激励也必须遵守所选输出的总开关。
        const int out = rt.value("Output", 1);
        if (out<1 || out>2 || io.out[out-1].muted || (matrix && (io.out[0].muted || io.out[1].muted)))
            throw std::invalid_argument("Selected output channel is off");
        if (external) {
            if (!io.out[out - 1].enabled ||
                (matrix && (!io.out[0].enabled || !io.out[1].enabled))) {
                throw std::invalid_argument("Enable each selected hardware output before sweeping");
            }
        }

        auto corrected = [&](J pt, int ref, int resp) {
            const double hz = pt.value("FrequencyHz", 0.0);
            if (!routed && inputs_[0].source > inputs_[1].source) {
                for (auto key : {"GainDb", "PhaseDeg", "UnwrappedPhaseDeg"}) {
                    if (pt.contains(key) && pt[key].is_number()) {
                        pt[key] = -pt[key].get<double>();
                    }
                }
            }
            const auto correction = response_correction(inputs_[resp-1].gain, inputs_[resp-1].delay_ns,
                                                        ref ? inputs_[ref-1].gain : 1.0,
                                                        ref ? inputs_[ref-1].delay_ns : 0.0);
            if (pt.contains("GainDb") && pt["GainDb"].is_number()) {
                pt["GainDb"] = pt["GainDb"].get<double>() + correction.gain_db;
            }
            for (auto key : {"PhaseDeg", "UnwrappedPhaseDeg"}) {
                if (pt.contains(key) && pt[key].is_number()) {
                    const double x = pt[key].get<double>() + correction.phase_deg(hz);
                    pt[key] = std::string(key) == "PhaseDeg"
                                  ? worksheet_phase_deg(x)
                                  : x;
                }
            }
            return pt;
        };

        const bool calibrated = req.value("ApplyCalibration", external);
        if (calibrated && !routed &&
            (!inputs_[0].enabled || !inputs_[1].enabled || inputs_[0].gain <= 0.0 ||
             inputs_[1].gain <= 0.0 || inputs_[0].source == inputs_[1].source)) {
            throw std::invalid_argument("Calibration needs two independent enabled inputs");
        }
        if (routed && (rx < 0 || rx > 2 || ry < 0 || ry > 2)) {
            throw std::invalid_argument("Invalid RF lane");
        }
        if (calibrated && routed) {
            for (int i = 1; i <= 2; ++i) {
                if ((!ry || i == rx || i == ry) && inputs_[i - 1].gain <= 0.0) {
                    throw std::invalid_argument("Invalid input calibration gain");
                }
            }
        }

        auto callbacks = progress;
        if (calibrated && progress.point) {
            callbacks.point = [&](const J &pt) {
                progress.point(corrected(pt, rx, ry ? ry : 1));
            };
        }

        // No steady generator may leak into the gaps between finite records.
        // Keep dds_mutex_ across the job; a monitor restart sees the saved pair.
        J reply;
        if (routed) {
            bx71_io_t idle = io;
            idle.out[0].enabled = 0;
            idle.out[1].enabled = 0;
            if (bx71_hw_io_set(hw_, &idle, 0)) {
                throw std::runtime_error(bx71_hw_last_error(hw_));
            }
            ++source_epoch_;
            try {
                reply = measure_rf_observed(hw_, req, {}, callbacks);
            } catch (...) {
                if (bx71_hw_io_set(hw_, &io, 0)) {
                    throw std::runtime_error("Sweep aborted: generator restore failed");
                }
                throw;
            }
            if (bx71_hw_io_set(hw_, &io, 0)) {
                throw std::runtime_error("Sweep complete: generator restore failed");
            }
        } else {
            reply = measure_rf_observed(hw_, req, {}, callbacks);
        }

        if (calibrated) {
            for (auto &pt : reply["Points"]) {
                pt = corrected(pt, rx, ry ? ry : 1);
            }
            if (routed) {
                for (auto &trace : reply["Traces"]) {
                    for (auto &pt : trace["Points"]) {
                        pt = corrected(pt, trace.at("Reference").get<int>(),
                                       trace.at("Response").get<int>());
                    }
                }
            }
        }

        reply["Calibrated"] = calibrated;
        reply["External"] = external;
        if (external) {
            reply["Dut"] = "external";
        }
        record_trace("RF_MEASURE", "Paired digital RF capture and analysis",
                     J{{"Mode", reply.at("Mode")},
                       {"Backend", reply.at("Backend")},
                       {"CaptureSamples", reply.at("CaptureSamples")}}
                         .dump());
        std::string response = reply.dump();
        finish_job(true);
        return response;
    } catch (...) {
        finish_job(false);
        throw;
    }
}

} // namespace bx71
