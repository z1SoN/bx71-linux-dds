#pragma once

#include "bx71_hw.h"
#include "signal.hpp"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>

namespace bx71 {
struct RfProgress;
struct BenchWindow;

// One stream per persistent client. Only immutable window coefficients are shared.
struct BenchChannel {
    PathFilterState filters;
    FilterDelay ac{};
    int hp_type = 0, lp_type = 0;
    double bandwidth = 0;
    Wave power;
    std::string coupling, window, precision;
    double rate = 0, hp = 0, lp = 0;
    uint64_t source_epoch = 0;
    uint64_t stream_id = 0, next_sample = 0;
    unsigned averages = 1, count = 0;
};

struct BenchHistory { BenchChannel channel[2]; };

class Engine {
public:
    explicit Engine(bx71_hw_mode_t mode, bool trace_stderr = false);
    ~Engine();

    Engine(const Engine &) = delete;
    Engine &operator=(const Engine &) = delete;

    bool is_open() const { return hw_ != nullptr; }
    bx71_hw_t *hw() const { return hw_; }

    /* Execute a raw "<op>\n<json>" request. Thread-safe:
     *   - Fast control ops ("capabilities", "status", "trace", "rta_fft")
     *     run without waiting on a long sweep.
     *   - Heavy sweep ops ("prepare", "window", "open-loop", "measure", "present")
     *     are serialized under job_mutex_ and can be canceled via request_abort(). */
    std::string execute(const std::string &raw_request, BenchHistory *stream = nullptr);
    bool hid_dds_gate(bool enabled, bool release = false);
    std::string hid_io(const std::string &op,const std::string &payload);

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
    std::string handle_rta_fft(const std::string &json_body);
    std::string handle_rf_measure(const std::string &json_body, const RfProgress &progress);
    std::string handle_rf_job(const std::string &op, const std::string &body);
    std::string handle_dds_switch(const std::string &op, const std::string &body);
    std::string handle_dds_set(const std::string &json_body);
    std::string handle_dds_capture(const std::string &json_body, BenchHistory &history);
    std::string handle_biquad_filter(const std::string &json_body);
    std::string handle_firmware_job(const std::string &op, const std::string &raw_request);
    void begin_job(const std::string &op);
    void finish_job(bool success);

    bx71_hw_t *hw_ = nullptr;
    bool trace_stderr_ = false;
    std::mutex job_mutex_;
    std::mutex rf_request_mutex_;
    std::mutex dds_mutex_;
    std::unique_ptr<BenchWindow> bench_window_;
    BenchHistory default_history_;
    uint64_t source_epoch_ = 0;
    struct Input {
        int source;
        bool enabled=true;
        double gain=1,offset=0,delay_ns=0;
        uint64_t revision=0;
        double level(int32_t code) const { return enabled ? gain*(code/2147483648.)+offset : 0.; }
    };
    std::array<Input,2> inputs_{{Input{0},Input{1}}};
    uint64_t io_revision_=0;
    std::string handle_io(const std::string &op,const std::string &body,bool hid=false);
    // 调用方已持有 dds_mutex_。配置、状态回读和采集共享同一份快照。
    void follow_bandwidth_locked(const J &req, bx71_io_t &cfg);
    void apply_io_locked(const J &req, bx71_io_t &cfg, bool hid);
    J io_status_locked(const bx71_io_t &cfg) const;
    void capture_io_locked(const std::string &op, const J &req, const bx71_io_t &cfg, J &reply);
    bool hid_started_out2_=false;
    uint32_t manual_rate_ = BX71_MONITOR_RATE_HZ;
    std::future<std::string> rf_task_;
    struct AsyncRfProgress;
    std::shared_ptr<AsyncRfProgress> rf_progress_;
    uint64_t rf_id_ = 0;
    std::string rf_reply_;
    std::atomic<bool> rf_cancel_{false};
    bool owns_dds_ = false;
    bool hid_started_dds_ = false;
    bool switch_dds_locked(bool enabled, bool hid);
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
