#include "bx71_engine.hpp"
#include "fw.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

extern "C" int bx71_job(const unsigned char *input, size_t size,
                        unsigned char **output, size_t *out_size);

namespace {

bx71::Engine *g_engine = nullptr;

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

const char *chirp_name(int type)
{
    switch (type) {
        case 0: return "ApChirp";
        case 1: return "LogChirp";
        case 2: return "FastSweep";
        default: return "Unknown";
    }
}

unsigned decode_b64_char(char c)
{
    if (c >= 'A' && c <= 'Z') return static_cast<unsigned>(c - 'A');
    if (c >= 'a' && c <= 'z') return static_cast<unsigned>(c - 'a' + 26);
    if (c >= '0' && c <= '9') return static_cast<unsigned>(c - '0' + 52);
    if (c == '+') return 62u;
    if (c == '/') return 63u;
    throw std::invalid_argument("Invalid Base64 character in float32 waveform");
}

std::vector<float> decode_f32_samples(const J &field)
{
    if (field.is_array()) {
        std::vector<float> out;
        out.reserve(field.size());
        for (const auto &v : field) out.push_back(v.get<float>());
        return out;
    }
    if (!field.is_string())
        throw std::invalid_argument("Samples must be a Base64 float32 string or float array");

    const std::string &s = field.get_ref<const std::string &>();
    if (s.empty()) return {};
    if (s.size() % 4 != 0) throw std::invalid_argument("Invalid Base64 length");
    size_t bytes = s.size() / 4 * 3 - (s.back() == '=' ? 1 : 0) - (s[s.size() - 2] == '=' ? 1 : 0);
    if (bytes % sizeof(float) != 0) throw std::invalid_argument("Incomplete float32 sample");
    std::vector<float> out(bytes / sizeof(float));
    auto *dst = reinterpret_cast<unsigned char *>(out.data());
    size_t j = 0;
    for (size_t i = 0; i < s.size(); i += 4) {
        bool pad2 = s[i + 2] == '=', pad3 = s[i + 3] == '=';
        unsigned v = (decode_b64_char(s[i]) << 18) | (decode_b64_char(s[i + 1]) << 12) |
                     ((pad2 ? 0u : decode_b64_char(s[i + 2])) << 6) |
                     (pad3 ? 0u : decode_b64_char(s[i + 3]));
        dst[j++] = static_cast<unsigned char>(v >> 16);
        if (!pad2) dst[j++] = static_cast<unsigned char>(v >> 8);
        if (!pad3) dst[j++] = static_cast<unsigned char>(v);
    }
    return out;
}

std::string format_error(const std::string &msg)
{
    return std::string("!BX71ERROR\n") + msg;
}

} // namespace

// C hooks linked by reused firmware/src/*.cpp modules.
extern "C" int bx71_poll(void)
{
    auto *eng = bx71::Engine::active_instance();
    return (eng && eng->is_aborted()) ? 1 : 0;
}

extern "C" int bx71_multiply(const double *input, double *output, unsigned count)
{
    auto *eng = bx71::Engine::active_instance();
    if (!eng || !eng->hw()) return -1;
    uint64_t t0 = now_us();
    int rc = bx71_hw_sweep_product(eng->hw(), input, output, count);
    double elapsed_ms = static_cast<double>(now_us() - t0) / 1000.0;
    bx71_hw_caps_t caps{};
    bx71_hw_get_caps(eng->hw(), &caps);
    bool is_sim = (caps.caps_flags & BX71_CAP_SIMULATED) != 0;
    char msg[160];
    std::snprintf(msg, sizeof(msg), "sweep_product rows=%u elapsed=%.3fms backend=%s rc=%d",
                  count, elapsed_ms, is_sim ? "SIM" : "PL-HW", rc);
    J meta = {{"Ip", "sweep_product"}, {"Rows", count}, {"ElapsedMs", elapsed_ms},
              {"Hardware", !is_sim}, {"Rc", rc}};
    eng->record_trace("PL_IP", msg, meta.dump());
    return rc;
}

namespace bx71 {

Engine *Engine::active_instance()
{
    return g_engine;
}

Engine::Engine(bx71_hw_mode_t mode, bool trace_stderr)
    : trace_stderr_(trace_stderr), start_epoch_ms_(now_ms())
{
    hw_ = bx71_hw_open(mode);
    g_engine = this;
    if (hw_) {
        bx71_hw_caps_t caps{};
        bx71_hw_get_caps(hw_, &caps);
        bool is_sim = (caps.caps_flags & BX71_CAP_SIMULATED) != 0;
        record_trace("BOOT", is_sim ? "Engine ready (SIM backend)" : "Engine ready (PL-HW backend)");
    }
}

void Engine::record_trace(const std::string &stage, const std::string &summary, const std::string &meta_json)
{
    uint64_t t = now_ms() - start_epoch_ms_;
    uint64_t seq = 0;
    {
        std::lock_guard<std::mutex> lk(state_mutex_);
        seq = next_trace_seq_++;
        trace_ring_.push_back({seq, t, stage, summary, meta_json});
        while (trace_ring_.size() > 256) trace_ring_.pop_front();
    }
    if (trace_stderr_) {
        std::fprintf(stderr, "[%8llu ms] #%-4llu %-8s %s\n",
                     static_cast<unsigned long long>(t),
                     static_cast<unsigned long long>(seq),
                     stage.c_str(),
                     summary.c_str());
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
            try { meta = J::parse(ev.meta_json); } catch (...) {}
            events.push_back({
                {"Seq", ev.seq},
                {"TimeMs", ev.t_ms},
                {"Stage", ev.stage},
                {"Summary", ev.summary},
                {"Meta", std::move(meta)}
            });
        }
    }
    J reply = {
        {"NextSeq", next_seq},
        {"Running", running_.load(std::memory_order_acquire)},
        {"CurrentOperation", current_op_},
        {"Events", std::move(events)}
    };
    return reply.dump();
}

Engine::~Engine()
{
    if (g_engine == this) g_engine = nullptr;
    bx71_hw_close(hw_);
    hw_ = nullptr;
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
    return abort_flag_.load(std::memory_order_acquire);
}

std::string Engine::status_json() const
{
    std::lock_guard<std::mutex> lk(state_mutex_);
    J reply = {
        {"Running", running_.load(std::memory_order_acquire)},
        {"CurrentOperation", current_op_},
        {"AbortRequested", is_aborted()},
        {"JobsCompleted", jobs_completed_.load(std::memory_order_acquire)},
        {"UptimeMs", now_ms() - start_epoch_ms_}
    };
    return reply.dump();
}

std::string Engine::handle_capabilities()
{
    bx71_hw_caps_t caps{};
    if (!hw_ || bx71_hw_get_caps(hw_, &caps) != 0)
        return format_error("Hardware capability query failed");

    char ver_str[32];
    std::snprintf(ver_str, sizeof(ver_str), "%u.%u.%u",
                  (caps.pl_version >> 16) & 0xFFu,
                  (caps.pl_version >> 8) & 0xFFu,
                  caps.pl_version & 0xFFu);

    J reply = {
        {"Engine", "bx71-linux-daemon"},
        {"EngineVersion", "2.0.0"},
        {"ProtocolVersion", 2},
        {"LegacyBxs1Compatible", true},
        {"PlMagic", caps.magic},
        {"PlVersion", ver_str},
        {"SimulatedHardware", (caps.caps_flags & BX71_CAP_SIMULATED) != 0},
        {"Capabilities", {
            {"SweepProductIp", (caps.caps_flags & BX71_CAP_SWEEP_PRODUCT) != 0},
            {"StreamingXfftF32Ip", (caps.caps_flags & BX71_CAP_XFFT_F32) != 0},
            {"HdmiVdmaDisplay", (caps.caps_flags & BX71_CAP_HDMI_VDMA) != 0},
            {"Dds1MhzLoopbackIp", (caps.caps_flags & BX71_CAP_DDS_LOOPBACK) != 0}
        }},
        {"Limits", {
            {"MaxSweepSamples", 4000000},
            {"MaxSweepProductRows", caps.max_sweep_rows},
            {"MinXfftPoints", caps.min_xfft_points},
            {"MaxXfftPoints", caps.max_xfft_points}
        }},
        {"Hdmi", {
            {"Locked", caps.hdmi_locked != 0},
            {"TestPatternEnabled", caps.hdmi_test_pattern != 0}
        }},
        {"FftBackend",
#ifdef BX71_USE_FFTW3
            "fftw3-double"
#else
            "builtin-radix2-bluestein"
#endif
        },
        {"Operations", {
            "capabilities", "status", "trace", "rta_fft", "hdmi_control",
            "dds_set", "dds_capture", "sweep_loopback",
            "prepare", "window", "open-loop", "measure", "present"
        }}
    };
    return reply.dump();
}

std::string Engine::handle_hdmi_control(const std::string &json_body)
{
    J req = J::parse(json_body);
    bool enable = req.value("TestPattern", false);
    if (!hw_ || bx71_hw_hdmi_set_test_pattern(hw_, enable ? 1 : 0) != 0)
        return format_error(hw_ ? bx71_hw_last_error(hw_) : "Hardware handle closed");

    bx71_hw_caps_t caps{};
    bx71_hw_get_caps(hw_, &caps);
    J reply = {
        {"Ok", true},
        {"TestPatternEnabled", caps.hdmi_test_pattern != 0},
        {"Locked", caps.hdmi_locked != 0}
    };
    return reply.dump();
}

std::string Engine::handle_rta_fft(const std::string &json_body)
{
    J req = J::parse(json_body);
    double rate = req.value("SampleRate", 48000.0);
    if (!(rate >= 1000.0 && rate <= 768000.0))
        throw std::invalid_argument("Invalid RTA sample rate");

    std::vector<float> samples = decode_f32_samples(req.at("Samples"));
    uint32_t n = static_cast<uint32_t>(samples.size());
    if (n < BX71_HW_MIN_XFFT_POINTS || n > BX71_HW_MAX_XFFT_POINTS || (n & (n - 1u)) != 0u)
        throw std::invalid_argument("RTA FFT length must be a power of 2 in [256, 16384]");

    std::vector<float> mags(n / 2u + 1u);
    uint64_t t0 = now_us();
    if (!hw_ || bx71_hw_rta_spectrum_f32(hw_, samples.data(), mags.data(), n) != 0)
        return format_error(hw_ ? bx71_hw_last_error(hw_) : "Hardware handle closed");
    double elapsed_ms = static_cast<double>(now_us() - t0) / 1000.0;

    bx71_hw_caps_t caps{};
    bx71_hw_get_caps(hw_, &caps);
    bool hw_accel = (caps.caps_flags & BX71_CAP_XFFT_F32) != 0 &&
                    (caps.caps_flags & BX71_CAP_SIMULATED) == 0;

    Wave freq_hz(mags.size()), mag_db(mags.size());
    const double bin_hz = rate / static_cast<double>(n);
    size_t peak_k = 1;
    float peak_db = -180.0f;
    for (size_t k = 0; k < mags.size(); ++k) {
        freq_hz[k] = static_cast<double>(k) * bin_hz;
        mag_db[k]  = static_cast<double>(mags[k]);
        if (k > 0 && mags[k] > peak_db) { peak_db = mags[k]; peak_k = k; }
    }

    char msg[180];
    std::snprintf(msg, sizeof(msg), "xfft n=%u rate=%.0fHz peak=%.1fHz(%.2fdBFS) elapsed=%.3fms backend=%s",
                  n, rate, peak_k * bin_hz, peak_db, elapsed_ms, hw_accel ? "PL-HW" : "SIM");
    record_trace("PL_FFT", msg, J{{"FftSize", n}, {"PeakHz", peak_k * bin_hz},
                                  {"PeakDbfs", peak_db}, {"ElapsedMs", elapsed_ms},
                                  {"Hardware", hw_accel}}.dump());

    J reply = {
        {"SampleRate", rate},
        {"FftSize", n},
        {"BinHz", bin_hz},
        {"HardwareAccelerated", hw_accel},
        {"FrequenciesHz", packed(freq_hz)},
        {"MagnitudeDbfs", packed(mag_db)}
    };
    return reply.dump();
}

std::string Engine::handle_firmware_job(const std::string &op, const std::string &raw_request)
{
    std::lock_guard<std::mutex> job_lk(job_mutex_);
    clear_abort();
    {
        std::lock_guard<std::mutex> st_lk(state_mutex_);
        current_op_ = op;
        running_.store(true, std::memory_order_release);
    }

    uint64_t t0 = now_us();
    {
        char rx_msg[220];
        std::string extra;
        try {
            auto nl = raw_request.find('\n');
            J req = J::parse(raw_request.data() + nl + 1, raw_request.data() + raw_request.size());
            if (req.contains("Config") && req["Config"].is_object()) {
                const J &c = req["Config"];
                char buf[140];
                std::snprintf(buf, sizeof(buf), " type=%s %.0f-%.0fHz %.2fs",
                              chirp_name(c.value("ChirpType", -1)),
                              c.value("StartFrequencyHz", 0.0),
                              c.value("StopFrequencyHz", 0.0),
                              c.value("DurationSeconds", 0.0));
                extra += buf;
            }
            if (req.contains("SampleRate") && req["SampleRate"].is_number()) {
                extra += " fs=" + std::to_string(req["SampleRate"].get<int>()) + "Hz";
            }
        } catch (...) {}
        std::snprintf(rx_msg, sizeof(rx_msg), "op=%s req=%zu B%s",
                      op.c_str(), raw_request.size(), extra.c_str());
        record_trace("RX_CMD", rx_msg, J{{"Op", op}, {"RequestBytes", raw_request.size()}}.dump());
    }

    unsigned char *out_buf = nullptr;
    size_t out_size = 0;
    int rc = bx71_job(reinterpret_cast<const unsigned char *>(raw_request.data()),
                      raw_request.size(), &out_buf, &out_size);
    double elapsed_ms = static_cast<double>(now_us() - t0) / 1000.0;

    {
        std::lock_guard<std::mutex> st_lk(state_mutex_);
        running_.store(false, std::memory_order_release);
        current_op_ = "idle";
        if (rc == 0) jobs_completed_.fetch_add(1, std::memory_order_relaxed);
    }

    if (rc != 0 || !out_buf) {
        std::free(out_buf);
        record_trace("ERROR", "op=" + op + " execution failed");
        return format_error("Board DSP job execution failed");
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
            } catch (...) {}
        }
        std::snprintf(done_msg, sizeof(done_msg), "op=%s elapsed=%.2fms reply=%zu B%s",
                      op.c_str(), elapsed_ms, reply.size(), extra.c_str());
        record_trace("DONE", done_msg, J{{"Op", op}, {"ElapsedMs", elapsed_ms}, {"ReplyBytes", reply.size()}}.dump());
    }
    return reply;
}

std::string Engine::handle_dds_set(const std::string &json_body)
{
    J req = json_body.empty() ? J::object() : J::parse(json_body);
    int wave_int = 0;
    if (req.contains("Wave") && req["Wave"].is_string()) {
        std::string w = req["Wave"].get<std::string>();
        if (w == "SINE" || w == "sine") wave_int = BX71_WAVE_SINE;
        else if (w == "SQUARE" || w == "square") wave_int = BX71_WAVE_SQUARE;
        else if (w == "TRIANGLE" || w == "triangle") wave_int = BX71_WAVE_TRIANGLE;
        else if (w == "SAWTOOTH" || w == "sawtooth") wave_int = BX71_WAVE_SAWTOOTH;
        else throw std::invalid_argument("Unknown DDS wave type");
    } else {
        wave_int = req.value("WaveType", 0);
    }

    double freq_hz = req.value("FrequencyHz", 100000.0);
    double gain = req.value("Gain", 0.8);
    uint32_t fs = static_cast<uint32_t>(req.value("SampleRateHz", 50000000));
    int loopback = req.value("LoopbackSel", 0);

    bx71_dds_state_t st{};
    if (!hw_ || bx71_hw_dds_config(hw_, static_cast<bx71_wave_type_t>(wave_int),
                                   freq_hz, gain, fs, loopback, &st) != 0) {
        return format_error(hw_ ? bx71_hw_last_error(hw_) : "Hardware handle closed");
    }

    static const char *kWaveNames[] = {"SINE", "SQUARE", "TRIANGLE", "SAWTOOTH"};
    const char *wname = (st.wave_type < 4u) ? kWaveNames[st.wave_type] : "UNKNOWN";
    char msg[180];
    std::snprintf(msg, sizeof(msg), "wave=%s f=%.2fHz PINC=%u Fs=%uHz div=%u gainQ15=%u",
                  wname, st.actual_freq_hz, st.pinc, st.sample_rate_hz, st.sample_div, st.gain_q15);
    record_trace("DDS_CFG", msg);

    J reply = {
        {"Ok", true},
        {"Wave", wname},
        {"WaveType", st.wave_type},
        {"ActualFreqHz", st.actual_freq_hz},
        {"Pinc", st.pinc},
        {"SampleRateHz", st.sample_rate_hz},
        {"SampleDiv", st.sample_div},
        {"GainQ15", st.gain_q15},
        {"GainNorm", static_cast<double>(st.gain_q15) / 32767.0},
        {"LoopbackSel", st.loopback_sel},
        {"SamplesPerCycle", st.actual_freq_hz > 0.0 ? (static_cast<double>(st.sample_rate_hz) / st.actual_freq_hz) : 0.0},
        {"NyquistHz", static_cast<double>(st.sample_rate_hz) * 0.5}
    };
    return reply.dump();
}

std::string Engine::handle_dds_capture(const std::string &json_body)
{
    J req = json_body.empty() ? J::object() : J::parse(json_body);
    uint32_t count = static_cast<uint32_t>(req.value("Samples", 2048));
    bool with_fft = req.value("IncludeSpectrum", true);

    std::vector<int16_t> raw(count);
    uint64_t t0 = now_us();
    if (!hw_ || bx71_hw_dds_capture_i16(hw_, raw.data(), count) != 0)
        return format_error(hw_ ? bx71_hw_last_error(hw_) : "Hardware handle closed");
    double cap_ms = static_cast<double>(now_us() - t0) / 1000.0;

    bx71_dds_state_t st{};
    bx71_hw_dds_get_state(hw_, &st);
    bx71_hw_caps_t caps{};
    bx71_hw_get_caps(hw_, &caps);
    bool hw_accel = (caps.caps_flags & BX71_CAP_DDS_LOOPBACK) != 0 &&
                    (caps.caps_flags & BX71_CAP_SIMULATED) == 0;

    // 编码 int16 小端 Base64 供网页或本地 UI 直接用 Int16Array 还原
    static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const auto *bytes = reinterpret_cast<const unsigned char *>(raw.data());
    const size_t nbytes = raw.size() * sizeof(int16_t);
    std::string b64((nbytes + 2) / 3 * 4, '=');
    for (size_t i = 0, j = 0; i < nbytes; i += 3, j += 4) {
        unsigned v = static_cast<unsigned>(bytes[i]) << 16;
        if (i + 1 < nbytes) v |= static_cast<unsigned>(bytes[i + 1]) << 8;
        if (i + 2 < nbytes) v |= bytes[i + 2];
        b64[j]     = kB64[(v >> 18) & 63];
        b64[j + 1] = kB64[(v >> 12) & 63];
        if (i + 1 < nbytes) b64[j + 2] = kB64[(v >> 6) & 63];
        if (i + 2 < nbytes) b64[j + 3] = kB64[v & 63];
    }

    J reply = {
        {"SampleRateHz", st.sample_rate_hz},
        {"ActualFreqHz", st.actual_freq_hz},
        {"Pinc", st.pinc},
        {"WaveType", st.wave_type},
        {"GainQ15", st.gain_q15},
        {"SampleCount", count},
        {"CaptureMs", cap_ms},
        {"HardwareAccelerated", hw_accel},
        {"SamplesI16Base64", std::move(b64)}
    };

    if (with_fft && count >= BX71_HW_MIN_XFFT_POINTS && count <= BX71_HW_MAX_XFFT_POINTS &&
        (count & (count - 1u)) == 0u) {
        std::vector<float> f32(count);
        for (uint32_t i = 0; i < count; ++i) f32[i] = static_cast<float>(raw[i]) / 32768.0f;
        std::vector<float> mags(count / 2u + 1u);
        if (bx71_hw_rta_spectrum_f32(hw_, f32.data(), mags.data(), count) == 0) {
            Wave mag_d(mags.size());
            for (size_t i = 0; i < mags.size(); ++i) mag_d[i] = static_cast<double>(mags[i]);
            reply["SpectrumDbfsBase64"] = packed(mag_d);
            reply["BinHz"] = static_cast<double>(st.sample_rate_hz) / static_cast<double>(count);
        }
    }
    return reply.dump();
}

std::string Engine::handle_sweep_loopback(const std::string &json_body)
{
    J req = json_body.empty() ? J::object() : J::parse(json_body);
    int chirp_type = req.value("ChirpType", 1); // 1=LogChirp, 2=FastSweep
    double start_hz = req.value("StartFrequencyHz", 100.0);
    double stop_hz = req.value("StopFrequencyHz", 10000.0);
    double dur_s = req.value("DurationSeconds", 0.35);
    double level_db = req.value("LevelDbfs", -20.0);
    int rate = req.value("SampleRate", 48000);
    int points = req.value("OutputPoints", 121);
    int ch2_delay = req.value("Ch2DelaySamples", 12);
    double ch2_atten_db = req.value("Ch2GainDb", -6.0);

    J cfg = {
        {"ChirpType", chirp_type},
        {"StartFrequencyHz", start_hz},
        {"StopFrequencyHz", stop_hz},
        {"DurationSeconds", dur_s},
        {"LevelDbfs", level_db},
        {"PhaseMode", 3},
        {"OutputPoints", points},
        {"ExtractHarmonics", true},
        {"InputFullScaleVoltageVrms", 2.0},
        {"OutputFullScaleVoltageVrms", 2.0},
        {"Channels", {
            {"TrackFirst", true}, {"LevelCh2Dbfs", level_db},
            {"DcCh1", 0.0}, {"DcCh2", 0.0}, {"EqMode", 0}, {"EqTable", nullptr}
        }},
        {"FastSweep", {
            {"Spacing", 0}, {"Points", std::clamp(points, 10, 128)}, {"TableHz", ""},
            {"TransitionCycles", 2.0}, {"DiscardCycles", 2.0}, {"MeasureCycles", 8.0},
            {"TransitionMs", 2.0}, {"DiscardMs", 2.0}, {"MeasureMs", 10.0},
            {"AutoTime", true}, {"MeasureThdn", false}
        }},
        {"Pilot", {"Enabled", false}}
    };

    J prep_req = {
        {"Config", cfg}, {"OutputRate", rate}, {"InputRate", rate},
        {"OutputCh1", true}, {"OutputCh2", true}, {"ExportWav", false}
    };
    J prep = fw_prepare(prep_req);
    Wave ref = wave(prep.at("Reference").at("Left"));

    // 构造 Ch2 已知延时 + 衰减的数字回环测试通道，便于在网页上直观核对幅频/相频/延时
    double ch2_scale = std::pow(10.0, ch2_atten_db / 20.0);
    int d = std::clamp(ch2_delay, 0, 2048);
    Wave rec2(ref.size() + static_cast<size_t>(d), 0.0);
    for (size_t i = 0; i < ref.size(); ++i) rec2[i + static_cast<size_t>(d)] = ref[i] * ch2_scale;

    J meas_req = {
        {"Config", cfg},
        {"SampleRate", rate},
        {"Primary", {
            {"Recorded", packed(ref)}, {"Reference", packed(ref)},
            {"SourceDescription", "BX71 Digital Loopback Ch1"},
            {"Right", false}, {"InputGainDb", 0.0}
        }},
        {"Secondary", {
            {"Recorded", packed(rec2)}, {"Reference", packed(ref)},
            {"SourceDescription", "BX71 Digital Loopback Ch2"},
            {"Right", true}, {"InputGainDb", 0.0}
        }},
        {"Presentation", {
            {"SelectedRight", false}, {"OpenLoop", false},
            {"ExcessMinHz", start_hz}, {"ExcessMaxHz", stop_hz}
        }}
    };
    return handle_firmware_job("measure", "measure\n" + meas_req.dump());
}

std::string Engine::execute(const std::string &raw_request)
{
    try {
        auto nl = raw_request.find('\n');
        if (nl == std::string::npos || nl == 0 || nl > 32)
            return format_error("Missing or invalid operation line");

        std::string op = raw_request.substr(0, nl);
        if (!op.empty() && op.back() == '\r') op.pop_back();
        std::string body = raw_request.substr(nl + 1);

        if (op == "capabilities")   return handle_capabilities();
        if (op == "status")         return status_json();
        if (op == "trace")          return handle_trace(body);
        if (op == "hdmi_control")   return handle_hdmi_control(body);
        if (op == "rta_fft")        return handle_rta_fft(body);
        if (op == "dds_set")        return handle_dds_set(body);
        if (op == "dds_capture")    return handle_dds_capture(body);
        if (op == "sweep_loopback") return handle_sweep_loopback(body);
        return handle_firmware_job(op, raw_request);
    } catch (const std::exception &e) {
        record_trace("ERROR", e.what());
        return format_error(e.what());
    }
}

} // namespace bx71
