#pragma once

#include "bx71_hw.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>

namespace bx71 {

class Engine {
public:
    explicit Engine(bx71_hw_mode_t mode, bool trace_stderr = false);
    ~Engine();

    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    bool is_open() const { return hw_ != nullptr; }
    bx71_hw_t *hw() const { return hw_; }

    /* Execute a raw "<op>\n<json>" request. Thread-safe:
     *   - Fast control ops ("capabilities", "status", "trace", "hdmi_control", "rta_fft")
     *     run without waiting on a long sweep.
     *   - Heavy sweep ops ("prepare", "window", "open-loop", "measure", "present")
     *     are serialized under job_mutex_ and can be canceled via request_abort(). */
    std::string execute(const std::string &raw_request);

    void request_abort();
    void clear_abort();
    bool is_aborted() const;
    std::string status_json() const;
    void record_trace(const std::string &stage, const std::string &summary, const std::string &meta_json = "{}");

    // Global bridge hooks used by reused DSP modules.
    static Engine *active_instance();

private:
    struct TraceEvent {
        uint64_t seq;
        uint64_t t_ms;
        std::string stage;
        std::string summary;
        std::string meta_json;
    };

    std::string handle_capabilities();
    std::string handle_trace(const std::string &json_body);
    std::string handle_hdmi_control(const std::string &json_body);
    std::string handle_rta_fft(const std::string &json_body);
    std::string handle_dds_set(const std::string &json_body);
    std::string handle_dds_capture(const std::string &json_body);
    std::string handle_sweep_loopback(const std::string &json_body);
    std::string handle_firmware_job(const std::string &op, const std::string &raw_request);

    bx71_hw_t *hw_ = nullptr;
    bool trace_stderr_ = false;
    std::mutex job_mutex_;
    mutable std::mutex state_mutex_;
    std::atomic<bool> abort_flag_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> jobs_completed_{0};
    std::string current_op_ = "idle";
    uint64_t start_epoch_ms_ = 0;
    uint64_t next_trace_seq_ = 1;
    std::deque<TraceEvent> trace_ring_;
};

} // namespace bx71
