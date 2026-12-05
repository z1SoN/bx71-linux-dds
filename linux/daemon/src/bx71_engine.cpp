/* ============================================================================
 * bx71_engine.cpp — 板端核心测量调度引擎（生命周期、能力发现、通用命令分发与共享工具）
 *
 * 模块分工：
 *   - bx71_engine.cpp     : Engine 生命周期、Trace/Status、Capabilities、RTA FFT、
 *                           Firmware Job 与统一 execute() 分发
 *   - engine_spectrum.cpp : 实时滤波、功率平均和结果打包，窗与寻峰由 DSP 模块完成
 *   - engine_rf.cpp       : 异步 RF 扫频作业调度、进度快照、2x2 路由与校准补偿
 *   - engine_io.cpp       : DDS 控制、双路配置与选路
 *   - engine_record.cpp   : 成对采集、有限记录与任意波形播放
 *   - engine_scope.cpp    : 示波取帧、通道叠加与频谱请求
 *   - engine_biquad.cpp   : 时分复用 FP64 Biquad 滤波器命令处理
 * ============================================================================ */

#include "bx71_engine_internal.hpp"
#include "rf_measure.hpp"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

extern "C" int bx71_job(const unsigned char *input, size_t size, unsigned char **output,
                        size_t *out_size);

namespace {

bx71::Engine *g_engine = nullptr;
thread_local bool g_async_rf_worker = false;

const char *chirp_name(int type)
{
    switch (type) {
        case 0: return "ApChirp";
        case 1: return "LogChirp";
        case 2: return "FastSweep";
        default: return "Unknown";
    }
}

} // namespace

// C hooks linked by reused linux/dsp/src/*.cpp modules.
extern "C" int bx71_poll(void)
{
    auto *eng = bx71::Engine::active_instance();
    return (eng && eng->is_aborted()) ? 1 : 0;
}

namespace bx71 {

namespace detail {

uint64_t now_ms()
{
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

uint64_t now_us()
{
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<microseconds>(steady_clock::now().time_since_epoch()).count());
}

std::string format_error(const std::string &msg)
{
    return std::string("!BX71ERROR\n") + msg;
}

std::string encode_pcm(const void *raw, size_t nbytes)
{
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto *bytes = reinterpret_cast<const unsigned char *>(raw);

    std::string b64((nbytes + 2) / 3 * 4, '=');
    for (size_t i = 0, j = 0; i < nbytes; i += 3, j += 4) {
        unsigned v = static_cast<unsigned>(bytes[i]) << 16;
        if (i + 1 < nbytes) v |= static_cast<unsigned>(bytes[i + 1]) << 8;
        if (i + 2 < nbytes) v |= bytes[i + 2];
        b64[j] = kB64[(v >> 18) & 63];
        b64[j + 1] = kB64[(v >> 12) & 63];
        if (i + 1 < nbytes) b64[j + 2] = kB64[(v >> 6) & 63];
        if (i + 2 < nbytes) b64[j + 3] = kB64[v & 63];
    }
    return b64;
}

int channel_index(const J &req)
{
    const J ch = req.value("Channel", J(1));
    if (!ch.is_number_integer() || ch < 1 || ch > 2) {
        throw std::invalid_argument("Channel must be 1 or 2");
    }
    return ch.get<int>() - 1;
}

bool is_async_rf_worker()
{
    return g_async_rf_worker;
}

void set_async_rf_worker(bool active)
{
    g_async_rf_worker = active;
}

} // namespace detail

Engine *Engine::active_instance()
{
    return g_engine;
}

Engine::Engine(bx71_hw_mode_t mode, bool trace_stderr)
    : trace_stderr_(trace_stderr), start_epoch_ms_(detail::now_ms())
{
    hw_ = bx71_hw_open(mode);
    g_engine = this;
    if (hw_) {
        bx71_hw_rf_cancel_hook(
            hw_, [](void *p) -> int { return static_cast<Engine *>(p)->is_aborted(); }, this);
        bx71_hw_caps_t caps{};
        bx71_hw_get_caps(hw_, &caps);
        const bool is_sim = (caps.caps_flags & BX71_CAP_SIMULATED) != 0;
        record_trace("BOOT",
                     is_sim ? "Engine ready (SIM backend)" : "Engine ready (PL-HW backend)");
    }
}

Engine::~Engine()
{
    rf_cancel_.store(true);
    if (rf_task_.valid()) rf_task_.wait();
    if (owns_dds_) {
        bx71_io_t cfg{};
        if (!bx71_hw_io_get(hw_, &cfg)) {
            cfg.out[0].enabled = 0;
            cfg.out[1].enabled = 0;
            bx71_hw_io_set(hw_, &cfg, 0);
        } else {
            bx71_hw_dds_set_enabled(hw_, 0);
        }
    }
    if (g_engine == this) g_engine = nullptr;
    bx71_hw_close(hw_);
    hw_ = nullptr;
}

void Engine::record_trace(const std::string &stage, const std::string &summary,
                          const std::string &meta_json)
{
    const uint64_t t = detail::now_ms() - start_epoch_ms_;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        seq = next_trace_seq_++;
        trace_ring_.push_back({seq, t, stage, summary, meta_json});
        while (trace_ring_.size() > 256) trace_ring_.pop_front();
    }
    if (trace_stderr_) {
        std::fprintf(stderr, "[%8llu ms] #%-4llu %-8s %s\n", static_cast<unsigned long long>(t),
                     static_cast<unsigned long long>(seq), stage.c_str(), summary.c_str());
        std::fflush(stderr);
    }
}

std::string Engine::handle_trace(const std::string &json_body)
{
    uint64_t since = 0;
    if (!json_body.empty()) {
        J req = J::parse(json_body);
        since = req.value("SinceSeq", static_cast<uint64_t>(0));
    }
    J events = J::array();
    uint64_t next_seq = 1;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        next_seq = next_trace_seq_;
        for (const auto &ev : trace_ring_) {
            if (ev.seq <= since) continue;
            J meta = J::object();
            try {
                meta = J::parse(ev.meta_json);
            } catch (...) {
            }
            events.push_back({{"Seq", ev.seq},
                              {"TimeMs", ev.t_ms},
                              {"Stage", ev.stage},
                              {"Summary", ev.summary},
                              {"Meta", std::move(meta)}});
        }
    }
    J reply = {{"NextSeq", next_seq},
               {"Running", running_.load(std::memory_order_acquire)},
               {"CurrentOperation", current_op_},
               {"Events", std::move(events)}};
    return reply.dump();
}

void Engine::request_abort()
{
    abort_flag_.store(true, std::memory_order_release);
}

void Engine::clear_abort()
{
    abort_flag_.store(false, std::memory_order_release);
}

bool Engine::is_aborted() const
{
    return abort_flag_.load(std::memory_order_acquire) ||
           (detail::is_async_rf_worker() && rf_cancel_.load());
}

std::string Engine::status_json() const
{
    std::lock_guard<std::mutex> lk(state_mutex_);
    J reply = {{"Running", running_.load(std::memory_order_acquire)},
               {"CurrentOperation", current_op_},
               {"AbortRequested", is_aborted()},
               {"JobsCompleted", jobs_completed_.load(std::memory_order_acquire)},
               {"UptimeMs", detail::now_ms() - start_epoch_ms_}};
    return reply.dump();
}

void Engine::begin_job(const std::string &op)
{
    clear_abort();
    std::lock_guard<std::mutex> st_lk(state_mutex_);
    current_op_ = op;
    running_.store(true, std::memory_order_release);
}

void Engine::finish_job(bool success)
{
    std::lock_guard<std::mutex> st_lk(state_mutex_);
    running_.store(false, std::memory_order_release);
    current_op_ = "idle";
    if (success) jobs_completed_.fetch_add(1, std::memory_order_relaxed);
}

std::string Engine::handle_capabilities()
{
    bx71_hw_caps_t caps{};
    if (!hw_ || bx71_hw_get_caps(hw_, &caps) != 0) {
        return detail::format_error("Hardware capability query failed");
    }

    char ver_str[32];
    std::snprintf(ver_str, sizeof(ver_str), "%u.%u.%u", (caps.pl_version >> 16) & 0xFFu,
                  (caps.pl_version >> 8) & 0xFFu, caps.pl_version & 0xFFu);

    J reply = {
        {"Engine", "bx71-linux-daemon"},
        {"EngineVersion", "5.2.0"},
        {"ProtocolVersion", 3},
        {"PlMagic", caps.magic},
        {"PlVersion", ver_str},
        {"SimulatedHardware", (caps.caps_flags & BX71_CAP_SIMULATED) != 0},
        {"Capabilities",
         {{"BoardMeters", true}, {"BlackmanHarrisAP", true},
          {"J3Rgb565", (caps.caps_flags & BX71_CAP_J3_RGB565) != 0},
          {"Dds1MhzLoopbackIp", (caps.caps_flags & BX71_CAP_DDS_LOOPBACK) != 0},
          {"RfLoopbackIp", (caps.caps_flags & BX71_CAP_RF_LOOPBACK) != 0},
          {"RfProgressSnapshots", (caps.caps_flags & BX71_CAP_RF_LOOPBACK) != 0},
          {"BenchSpectrumOptions", true},
          {"PreciseSpectrum", true}, {"Q31Rta", true}, {"SteppedProfiles", true},
          {"ToneWindows", (caps.caps_flags & BX71_CAP_TONE_WINDOWS) != 0},
          {"TonePlan", (caps.caps_flags & BX71_CAP_TONE_PLAN) != 0},
          {"OutputGate", true}, {"Tpdf32", (caps.caps_flags & BX71_CAP_TPDF32) != 0},
          {"MonitorHalfband", (caps.caps_flags & BX71_CAP_HALFBAND) != 0},
          {"ContinuousDma", (caps.caps_flags & BX71_CAP_STREAM_DMA) != 0},
          {"Cic8Fir31", (caps.caps_flags & BX71_CAP_STREAM_DMA) != 0},
          {"UnifiedFabric", (caps.caps_flags & BX71_CAP_FABRIC) != 0},
          {"PairedOverlay", (caps.caps_flags & BX71_CAP_DUPLEX_Q31) != 0},
          {"DuplexQ31", (caps.caps_flags & BX71_CAP_DUPLEX_Q31) != 0},
          {"ConverterInterface", (caps.caps_flags & BX71_CAP_CONVERTER_IO) != 0},
          {"BenchFilterTypes", true},
          {"BenchMonitorHistory", true}}},
        {"Limits",
         {{"Inputs", 2}, {"Outputs", 2}, {"MaxSweepSamples", 4000000},
          {"BenchSpectrumMaxSamples",
           BX71_HW_MAX_CAP_SAMPLES},
          {"RfSampleRateHz", BX71_RF_SAMPLE_RATE_HZ},
          {"RfMinHz", 0.1},
          {"RfMaxHz", 25000000},
          {"BiquadTdmSlots", BX71_HW_BIQUAD_MAX_SLOTS},
          {"BiquadTdmSectionsPerSlot", BX71_HW_BIQUAD_MAX_SECTIONS}}},
        {"FftBackend",
#ifdef BX71_USE_FFTW3
         "fftw3-double"
#else
         "builtin-radix2-bluestein"
#endif
        },
        {"Operations",
         {"capabilities", "status", "trace", "rta_fft", "dds_set", "dds_capture",
          "dds_status", "dds_enable", "biquad_filter", "prepare", "window", "open-loop", "measure",
          "present", "io_status", "io_set", "io_capture", "io_record", "io_sequence",
          "rf_measure", "rf_begin", "rf_poll", "rf_cancel"}}};

    return reply.dump();
}

std::string Engine::handle_rta_fft(const std::string &json_body)
{
    J req = J::parse(json_body);
    const double rate = req.value("SampleRate", 48000.0);
    if (!(rate >= 1000.0 && rate <= 768000.0)) {
        throw std::invalid_argument("Invalid RTA sample rate");
    }

    // 频谱输入始终按有符号 Q31 解析，预览仅在加窗后转 FP32。
    if (req.contains("SamplesQ31")) {
        const auto &codes=req.at("SamplesQ31");
        if(req.contains("Samples") || !codes.is_array() || codes.size()>BX71_HW_MAX_CAP_SAMPLES)
            throw std::invalid_argument("Specify one Q31 sample array");
        Wave input;
        input.reserve(codes.size());
        for (const auto &code:codes) {
            if (!code.is_number_integer() || code<INT32_MIN || code>INT32_MAX)
                throw std::invalid_argument("Expected signed Q31 code");
            input.push_back(code.get<int32_t>()/2147483648.);
        }
        std::unique_ptr<BenchWindow> window;
        J frame={{"NativeQ31",true}};
        auto options=req;
        options.erase("SamplesQ31");
        options["Window"]=req.value("Window",std::string("Hann"));
        detail::append_bench_spectrum(frame,hw_,std::move(input),rate,options,window,{},0);
        Wave axes(codes.size()/2+1);
        for(size_t k=0;k<axes.size();k++) axes[k]=rate*k/codes.size();
        frame["FrequenciesHz"]=packed(axes);
        frame["MagnitudeDbfs"]=std::move(frame["SpectrumDbfsBase64"]);
        frame.erase("SpectrumDbfsBase64");
        frame["FftSize"]=codes.size();
        frame["SampleRate"]=rate;
        frame["HardwareAccelerated"]=false;
        return frame.dump();
    }
    throw std::invalid_argument("RTA requires SamplesQ31");
}

std::string Engine::handle_firmware_job(const std::string &op, const std::string &raw_request)
{
    std::lock_guard<std::mutex> job_lk(job_mutex_);
    begin_job(op);

    const uint64_t t0 = detail::now_us();
    {
        char rx_msg[220];
        std::string extra;
        try {
            const auto nl = raw_request.find('\n');
            J req = J::parse(raw_request.data() + nl + 1, raw_request.data() + raw_request.size());
            if (req.contains("Config") && req["Config"].is_object()) {
                const J &c = req["Config"];
                char buf[140];
                std::snprintf(buf, sizeof(buf), " type=%s %.0f-%.0fHz %.2fs",
                              chirp_name(c.value("ChirpType", -1)),
                              c.value("StartFrequencyHz", 0.0), c.value("StopFrequencyHz", 0.0),
                              c.value("DurationSeconds", 0.0));
                extra += buf;
            }
            if (req.contains("SampleRate") && req["SampleRate"].is_number()) {
                extra += " fs=" + std::to_string(req["SampleRate"].get<int>()) + "Hz";
            }
        } catch (...) {
        }
        std::snprintf(rx_msg, sizeof(rx_msg), "op=%s req=%zu B%s", op.c_str(), raw_request.size(),
                      extra.c_str());
        record_trace("RX_CMD", rx_msg,
                     J{{"Op", op}, {"RequestBytes", raw_request.size()}}.dump());
    }

    unsigned char *out_buf = nullptr;
    size_t out_size = 0;
    const int rc = bx71_job(reinterpret_cast<const unsigned char *>(raw_request.data()),
                            raw_request.size(), &out_buf, &out_size);
    const double elapsed_ms = static_cast<double>(detail::now_us() - t0) / 1000.0;

    finish_job(rc == 0 && out_buf);

    if (rc != 0 || !out_buf) {
        std::free(out_buf);
        record_trace("ERROR", "op=" + op + " execution failed");
        return detail::format_error("Board DSP job execution failed");
    }

    std::string reply(reinterpret_cast<const char *>(out_buf), out_size);
    std::free(out_buf);

    if (reply.rfind("!BX71ERROR", 0) == 0) {
        record_trace("ERROR", "op=" + op + " " + reply.substr(11));
    } else {
        char done_msg[220];
        std::string extra;
        if (op == "measure") {
            try {
                J r = J::parse(reply);
                if (r.contains("Primary") && r["Primary"].is_object()) {
                    extra += " ch1_delay=" + std::to_string(r["Primary"].value("EstimatedDelaySamples", 0));
                }
                if (r.contains("Secondary") && r["Secondary"].is_object()) {
                    extra += " ch2_delay=" + std::to_string(r["Secondary"].value("EstimatedDelaySamples", 0));
                }
            } catch (...) {
            }
        }
        std::snprintf(done_msg, sizeof(done_msg), "op=%s elapsed=%.2fms reply=%zu B%s", op.c_str(),
                      elapsed_ms, reply.size(), extra.c_str());
        record_trace("DONE", done_msg,
                     J{{"Op", op}, {"ElapsedMs", elapsed_ms}, {"ReplyBytes", reply.size()}}.dump());
    }
    return reply;
}

std::string Engine::execute(const std::string &raw_request, BenchHistory *stream)
{
    try {
        const auto nl = raw_request.find('\n');
        if (nl == std::string::npos || nl == 0 || nl > 32) {
            return detail::format_error("Missing or invalid operation line");
        }

        std::string op = raw_request.substr(0, nl);
        if (!op.empty() && op.back() == '\r') op.pop_back();
        const std::string body = raw_request.substr(nl + 1);

        if (op == "capabilities") return handle_capabilities();
        if (op == "status") return status_json();
        if (op == "trace") return handle_trace(body);
        if (op == "rta_fft") return handle_rta_fft(body);
        if (op == "rf_measure") return handle_rf_measure(body, {});
        if (op == "rf_begin" || op == "rf_poll" || op == "rf_cancel") {
            return handle_rf_job(op, body);
        }
        if (op == "dds_enable" || op == "dds_status") return handle_dds_switch(op, body);
        if (op == "io_status" || op == "io_set" || op == "io_capture" || op == "io_record" ||
            op == "io_sequence") {
            return handle_io(op, body);
        }
        if (op == "dds_set") return handle_dds_set(body);
        if (op == "dds_capture") {
            return handle_dds_capture(body, stream ? *stream : default_history_);
        }
        if (op == "biquad_filter") return handle_biquad_filter(body);
        return handle_firmware_job(op, raw_request);
    } catch (const std::exception &e) {
        record_trace("ERROR", e.what());
        return detail::format_error(e.what());
    }
}

} // namespace bx71
