// DDS 开关与双路配置。RPC 和 HID 共用同一把锁，避免读到半次配置。
#include "bx71_engine_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <stdexcept>
#include <vector>

namespace bx71 {

bool Engine::switch_dds_locked(bool enabled, bool hid)
{
    const int before = bx71_hw_dds_is_enabled(hw_);
    if (before < 0 || bx71_hw_dds_set_enabled(hw_, enabled) != 0) {
        return false;
    }
    if (before != int(enabled)) {
        ++source_epoch_;
        ++io_revision_;
    }
    // Only the session that opened a stopped gate may close it on disconnect.
    hid_started_dds_ = hid && enabled && (!before || hid_started_dds_);
    bx71_io_t io{};
    owns_dds_ = enabled || (!bx71_hw_io_get(hw_, &io) && io.out[1].enabled);
    return true;
}

bool Engine::hid_dds_gate(bool enabled, bool release)
{
    std::lock_guard<std::mutex> guard(dds_mutex_);
    if (release && hid_started_out2_) {
        bx71_io_t io{};
        if (bx71_hw_io_get(hw_, &io)) return false;
        io.out[1].enabled = 0;
        if (hid_started_dds_) io.out[0].enabled = 0;
        if (bx71_hw_io_set(hw_, &io, 0)) return false;
        hid_started_dds_ = false;
        hid_started_out2_ = false;
        ++source_epoch_;
        ++io_revision_;
        return true;
    }
    if (release && !hid_started_dds_) return true;
    return switch_dds_locked(enabled, true);
}

std::string Engine::hid_io(const std::string &op, const std::string &payload)
{
    try {
        return handle_io(op, payload, true);
    } catch (const std::exception &e) {
        return detail::format_error(e.what());
    }
}

std::string Engine::handle_dds_switch(const std::string &op, const std::string &body)
{
    std::lock_guard<std::mutex> guard(dds_mutex_);
    if (op == "dds_enable") {
        const bool enabled = J::parse(body).at("Enabled").get<bool>();
        if (!switch_dds_locked(enabled, false)) {
            throw std::runtime_error("DDS gate write/readback failed");
        }
    }
    const int enabled = bx71_hw_dds_is_enabled(hw_);
    if (enabled < 0) {
        throw std::runtime_error("DDS control unavailable");
    }
    return J{{"Enabled", enabled == 1}}.dump();
}

std::string Engine::handle_dds_set(const std::string &json_body)
{
    std::lock_guard<std::mutex> guard(dds_mutex_);
    J req = json_body.empty() ? J::object() : J::parse(json_body);

    int wave_int = 0;
    if (req.contains("Wave") && req["Wave"].is_string()) {
        const std::string w = req["Wave"].get<std::string>();
        if (w == "SINE" || w == "sine") wave_int = BX71_WAVE_SINE;
        else if (w == "SQUARE" || w == "square") wave_int = BX71_WAVE_SQUARE;
        else if (w == "TRIANGLE" || w == "triangle") wave_int = BX71_WAVE_TRIANGLE;
        else if (w == "SAWTOOTH" || w == "sawtooth") wave_int = BX71_WAVE_SAWTOOTH;
        else throw std::invalid_argument("Unknown DDS wave type");
    } else {
        wave_int = req.value("WaveType", 0);
    }

    const double freq_hz = req.value("FrequencyHz", 100000.0);
    const double gain = req.value("Gain", 0.8);
    const uint32_t fs = static_cast<uint32_t>(req.value("SampleRateHz", BX71_MONITOR_RATE_HZ));
    const int loopback = req.value("LoopbackSel", 0);

    bx71_dds_state_t before{};
    const bool known = hw_ && bx71_hw_dds_get_state(hw_, &before) == 0;
    bx71_dds_state_t st{};
    if (!hw_ || bx71_hw_dds_config(hw_, static_cast<bx71_wave_type_t>(wave_int), freq_hz, gain, fs,
                                   loopback, &st) != 0) {
        return detail::format_error(hw_ ? bx71_hw_last_error(hw_) : "Hardware handle closed");
    }

    manual_rate_ = fs;
    ++io_revision_;
    if (!known || before.sample_div != st.sample_div || before.loopback_sel != st.loopback_sel) {
        ++source_epoch_;
    }

    static const char *kWaveNames[] = {"SINE", "SQUARE", "TRIANGLE", "SAWTOOTH"};
    const char *wname = (st.wave_type < 4u) ? kWaveNames[st.wave_type] : "UNKNOWN";
    char msg[180];
    std::snprintf(msg, sizeof(msg), "wave=%s f=%.2fHz PINC=%u Fs=%uHz div=%u gainQ15=%u", wname,
                  st.actual_freq_hz, st.pinc, st.sample_rate_hz, st.sample_div, st.gain_q15);
    record_trace("DDS_CFG", msg);

    J reply = {{"Ok", true},
               {"Wave", wname},
               {"WaveType", st.wave_type},
               {"ActualFreqHz", st.actual_freq_hz},
               {"Pinc", st.pinc},
               {"SampleRateHz", st.sample_rate_hz},
               {"SampleDiv", st.sample_div},
               {"GainQ15", st.gain_q15},
               {"GainNorm", static_cast<double>(st.gain_q15) / 32767.0},
               {"LoopbackSel", st.loopback_sel},
               {"SamplesPerCycle", st.actual_freq_hz > 0.0
                                       ? (static_cast<double>(st.sample_rate_hz) / st.actual_freq_hz)
                                       : 0.0},
               {"NyquistHz", static_cast<double>(st.sample_rate_hz) * 0.5}};
    return reply.dump();
}

// 面板和 Web 共用同一时基。省略带宽的原码读取不重配硬件，保留诊断协议兼容性。
// 取整分频后再换算，40 kHz 和 1 MHz 档的实际采样率分别为 160256 和 4166667。
void Engine::follow_bandwidth_locked(const J &req, bx71_io_t &cfg)
{
    if (!req.contains("BandwidthHz")) return;
    const auto &value = req.at("BandwidthHz");
    if (!value.is_number_integer() || value < 0 || value > 25000000 || (value != 0 && value < 1000))
        throw std::invalid_argument("Bad monitor bandwidth");
    const unsigned bw = value.get<unsigned>();
    const unsigned div = bw ? std::max(1u, BX71_MONITOR_RATE_HZ / (4 * bw)) : 1u;
    bx71_dds_state_t st{};
    if (bx71_hw_dds_get_state(hw_, &st)) throw std::runtime_error("Cannot read monitor rate");
    if (div == st.sample_div) return;
    cfg.rate_hz = static_cast<unsigned>(std::llround(double(BX71_MONITOR_RATE_HZ) / div));
    if (bx71_hw_io_set(hw_, &cfg, 0)) throw std::runtime_error(bx71_hw_last_error(hw_));
    ++source_epoch_;
}

std::string Engine::handle_io(const std::string &op, const std::string &body, bool hid)
{
    std::lock_guard<std::mutex> lock(dds_mutex_);
    bx71_io_t cfg{};
    if (bx71_hw_io_get(hw_, &cfg)) {
        throw std::invalid_argument("Duplex bitstream required");
    }

    J req = body.empty() ? J::object() : J::parse(body);
    if (!req.is_object()) {
        throw std::invalid_argument("Expected IO object");
    }

    if (op == "io_set") apply_io_locked(req, cfg, hid);
    if (op == "io_capture") follow_bandwidth_locked(req, cfg);
    J reply = io_status_locked(cfg);
    if (op == "io_capture" || op == "io_record" || op == "io_sequence") {
        capture_io_locked(op, req, cfg, reply);
    }
    return reply.dump();
}

// 将稀疏的 Channel=1/2 请求映射到固定槽位。缺少的通道保持原配置，重复写入则拒绝整批。
static std::array<const J *, 2> channel_updates(const J &req, const char *key)
{
    std::array<const J *, 2> updates{};
    if (!req.contains(key)) return updates;
    const auto &items = req.at(key);
    if (!items.is_array() || items.size() > updates.size()) {
        throw std::invalid_argument("Expected up to two channels");
    }
    for (const auto &item : items) {
        if (!item.is_object() || !item.contains("Channel")) {
            throw std::invalid_argument("Channel is required");
        }
        const auto i = detail::channel_index(item);
        if (updates[i]) throw std::invalid_argument("Duplicate channel");
        updates[i] = &item;
    }
    return updates;
}

// 所有通道先在局部副本上校验，硬件配置成功后才更新选路、所有权和历史版本。
void Engine::apply_io_locked(const J &req, bx71_io_t &cfg, bool hid)
{
    auto inputs = inputs_;
    bool owned[2] = {hid_started_dds_, hid_started_out2_};
    const auto outputs = channel_updates(req, "Outputs");
    const auto routes = channel_updates(req, "Inputs");

    for (int i = 0; i < 2; ++i) {
        if (!outputs[i]) continue;
        const J &item = *outputs[i];
        auto &o = cfg.out[i];
        o.hz = item.value("FrequencyHz", o.hz);
        o.gain = item.value("Gain", o.gain);
        if (item.contains("OutputEnabled")) {
            if (!item["OutputEnabled"].is_boolean()) throw std::invalid_argument("OutputEnabled must be boolean");
            o.muted = !item["OutputEnabled"].get<bool>();
        }
        if (item.contains("Dither")) {
            if (!item["Dither"].is_boolean()) throw std::invalid_argument("Dither must be boolean");
            o.dither = item["Dither"].get<bool>();
        }
        o.offset = item.value("OffsetFs", o.offset);
        o.phase_deg = item.value("PhaseDeg", o.phase_deg);
        if (item.contains("Enabled")) {
            const bool enable = item.at("Enabled").get<bool>();
            owned[i] = hid && enable && (!o.enabled || owned[i]);
            o.enabled = enable;
        }
        const J wave = item.value("WaveType", J(o.wave));
        if (!wave.is_number_integer() || wave < 0 || wave > 3) {
            throw std::invalid_argument("Invalid waveform");
        }
        o.wave = wave.get<unsigned>();
    }

    for (int i = 0; i < 2; ++i) {
        if (!routes[i]) continue;
        const J &item = *routes[i];
        auto &in = inputs[i];
        in.enabled = item.value("Enabled", in.enabled);
        in.delay_ns = item.value("DelayNs", in.delay_ns);
        if (!(std::abs(in.delay_ns) <= 1e9)) {
            throw std::invalid_argument("Invalid channel delay");
        }
        in.gain = item.value("Gain", in.gain);
        in.offset = item.value("OffsetFs", in.offset);
        const J source = item.value("Source", J(in.source + 1));
        if (!source.is_number_integer() || source < 1 || source > 2 ||
            !(in.gain >= 0.0 && in.gain <= 16.0 && std::abs(in.offset) <= 1.0)) {
            throw std::invalid_argument("IN gain 0..16, offset +/-1 FS, source 1 or 2");
        }
        in.source = source.get<int>() - 1;
    }

    const J fs = req.value("SampleRateHz", J(cfg.rate_hz));
    if (!fs.is_number_integer() || fs < 1000 || fs > BX71_MONITOR_RATE_HZ) {
        throw std::invalid_argument("Shared rate 1 kSa/s to 50 MSa/s");
    }
    cfg.rate_hz = fs.get<unsigned>();
    const unsigned sync = req.value("Sync", false) ? 3u : 0u;
    const bool external = req.value("External", cfg.external != 0);
    const bool route_changed = external != (cfg.external != 0);
    cfg.external = external;

    if (outputs[0] || outputs[1] || req.contains("SampleRateHz") || sync || route_changed) {
        if (bx71_hw_io_set(hw_, &cfg, sync)) {
            throw std::invalid_argument(bx71_hw_last_error(hw_));
        }
        if (route_changed) ++source_epoch_;
        if (req.contains("SampleRateHz")) manual_rate_ = cfg.rate_hz;
        hid_started_dds_ = owned[0];
        hid_started_out2_ = owned[1];
        owns_dds_ = cfg.out[0].enabled || cfg.out[1].enabled;
    }
    for (int i = 0; i < 2; ++i) {
        if (routes[i] || outputs[inputs[i].source] || sync || req.contains("SampleRateHz")) {
            ++inputs[i].revision;
        }
    }
    inputs_ = inputs;
    ++io_revision_;
}

// 请求速率、实际速率和相位步长分别来自手动设置、监视分频和发生器时钟。
J Engine::io_status_locked(const bx71_io_t &cfg) const
{
    bx71_dds_state_t st{};
    bx71_hw_dds_get_state(hw_, &st);
    bx71_hw_caps_t flags{};
    bx71_hw_get_caps(hw_, &flags);
    const double refclk =
        BX71_RF_SAMPLE_RATE_HZ;

    J reply = {{"Inputs", J::array()},
               {"Outputs", J::array()},
               {"Revision", io_revision_},
               {"External", cfg.external != 0},
               {"SampleRateHz", st.sample_rate_hz},
               {"ManualRateHz", manual_rate_},
               {"Decimation", st.sample_div}};
    for (int i = 0; i < 2; ++i) {
        const auto &o = cfg.out[i];
        const auto &in = inputs_[i];
        reply["Outputs"].push_back(
            {{"Channel", i + 1},
             {"Enabled", o.enabled != 0},
             {"OutputEnabled", o.muted == 0},
             {"Dither", o.dither != 0},
             {"WaveType", o.wave},
             {"FrequencyHz", o.hz},
             {"Gain", o.gain},
             {"OffsetFs", o.offset},
             {"PhaseDeg", o.phase_deg},
             {"PhaseStep", std::to_string((uint64_t)std::llround(std::ldexp(o.hz / refclk, 64)))}});
        reply["Inputs"].push_back({{"Channel", i + 1},
                                   {"Enabled", in.enabled},
                                   {"Gain", in.gain},
                                   {"OffsetFs", in.offset},
                                   {"DelayNs", in.delay_ns},
                                   {"Source", in.source + 1}});
    }
    if ((flags.caps_flags & BX71_CAP_HALFBAND) && (cfg.external || st.sample_div>1)) {
        reply["MonitorPrefilter"]="Halfband31";
        reply["MonitorGroupDelayTicks"]=15;
    }
    return reply;
}

} // namespace bx71
