// 示波与监视共用一次采集。只有显示通道应用输入校正，触发数据始终来自物理通道。
#include "bx71_engine_internal.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <utility>

namespace bx71 {
namespace {

J monitor_options(const J &req, unsigned channel)
{
    J options = req;
    options["MonitorPath"] = true;
    if (!req.contains("Channels")) return options;
    const auto &channels = req.at("Channels");
    const auto &overrides = channels[channel];
    for (auto key : {"HighPassHz", "HighPassType", "LowPassHz", "LowPassType", "LowPassAuto", "Coupling",
                     "Window", "Averages", "ResetAveraging", "Precision"}) {
        if (overrides.contains(key)) options[key] = overrides.at(key);
    }
    return options;
}

} // namespace

std::string Engine::handle_dds_capture(const std::string &json_body, BenchHistory &client)
{
    std::lock_guard<std::mutex> guard(dds_mutex_);
    J req = json_body.empty() ? J::object() : J::parse(json_body);

    const int channel = detail::channel_index(req);
    auto &history = client.channel[channel];
    bx71_io_t pair{};
    if (bx71_hw_io_get(hw_, &pair)) throw std::runtime_error("Cannot read paired capture settings");
    const bool with_fft = req.value("IncludeSpectrum", true);
    const bool overlay = req.value("Overlay", false);
    if (overlay && !with_fft) {
        throw std::invalid_argument("Overlay requires a paired bench capture");
    }
    if (overlay && req.contains("Channels") &&
        (!req.at("Channels").is_array() || req.at("Channels").size() != 2)) {
        throw std::invalid_argument("Expected two channel configurations");
    }
    const auto requested = req.value("Samples", J(with_fft ? BX71_HW_MAX_CAP_SAMPLES : 2048u));
    if (!requested.is_number_integer() || requested < 64 || requested > BX71_HW_MAX_CAP_SAMPLES) {
        throw std::invalid_argument("Invalid scope frame length");
    }
    uint32_t count = requested.get<uint32_t>();
    if (count & 1u) {
        throw std::invalid_argument("Invalid scope frame length");
    }

    bx71_dds_state_t st{};
    if (!hw_ || bx71_hw_dds_get_state(hw_, &st)) {
        return detail::format_error("Cannot read DDS capture settings");
    }

    if (with_fft) {
        if (count < BX71_HW_MIN_PREVIEW_POINTS || (count & (count - 1u))) {
            throw std::invalid_argument("Bench FFT length must be a power of two in [256, 32768]");
        }
        follow_bandwidth_locked(req, pair);
        if (bx71_hw_dds_get_state(hw_, &st)) throw std::runtime_error("Cannot read monitor rate");
        // A single continuous snapshot must fit the 1.5 s capture timeout.
        while (count > st.sample_rate_hz && count > BX71_HW_MIN_PREVIEW_POINTS) {
            count /= 2;
        }
    }

    std::vector<int16_t> pcm(count);
    std::vector<int32_t> xy(2 * count);
    bx71_capture_info_t info{};
    const uint64_t t0 = detail::now_us();
    const int rc = bx71_hw_io_capture(hw_, xy.data(), count, &info);
    if (rc) {
        history = {};
        return detail::format_error(bx71_hw_last_error(hw_));
    }
    const double cap_ms = double(detail::now_us() - t0) / 1000.0;
    bx71_hw_caps_t caps{};
    bx71_hw_get_caps(hw_, &caps);
    const bool hw_accel =
        (caps.caps_flags & BX71_CAP_DDS_LOOPBACK) && !(caps.caps_flags & BX71_CAP_SIMULATED);

    // 只复制很小的帧头，不把已编码的主通道波形再复制进 Peer。
    J header = {{"SampleRateHz", st.sample_rate_hz},
                {"SampleCount", count},
                {"CaptureMs", cap_ms},
                {"HardwareAccelerated", hw_accel},
                {"ManualRateHz", manual_rate_}};
    {
        header["StreamId"] = info.stream_id;
        header["FirstSample"] = info.first_sample;
        header["ProducedSamples"] = info.produced;
        header["SkippedSamples"] = info.skipped;
        header["Decimation"] = st.sample_div;
        header["AntiAlias"] = st.sample_div > 1 ? "CIC8+FIR31" : "Bypass";
    }

    const bool trigger = overlay && req.value("TriggerData", false);
    std::vector<int32_t> trigger_codes(trigger ? count : 0);
    auto make_channel = [&](J &frame, unsigned lane) {
        // 只请求示波时不分配双精度波形。频谱使用未削顶的值，I16 回放按协议饱和。
        Wave samples(with_fft ? count : 0);
        auto source = st;
        {
            const auto &in = inputs_[lane];
            const auto &out = pair.out[in.source];
            source.actual_freq_hz = out.hz;
            source.wave_type = out.wave;
            source.gain_q15 = static_cast<uint32_t>(std::lround(out.gain * 32767.0));
            source.pinc = static_cast<uint32_t>(std::llround(out.hz * (4294967296.0 / BX71_HW_DDS_CLOCK_HZ)));
            frame["Channel"] = lane + 1;
            frame["InputSource"] = in.source + 1;
            frame["InputEnabled"] = in.enabled;
            frame["NativeQ31"] = true;
            frame["External"] = pair.external != 0;
            frame["Revision"] = io_revision_;
            for (size_t i = 0; i < count; ++i) {
                const double value = in.level(xy[2 * i + in.source]);
                if (with_fft) samples[i] = value;
                pcm[i] = static_cast<int16_t>(std::lround(std::clamp(value * 32768.0, -32768.0, 32767.0)));
                if (trigger) trigger_codes[i] = xy[2 * i + lane];
            }
            if (trigger) {
                frame["TriggerQ31"] = detail::encode_pcm(trigger_codes.data(), count * sizeof(int32_t));
                frame["TriggerGain"] = in.enabled ? in.gain : 0.0;
                frame["TriggerOffset"] = in.enabled ? in.offset : 0.0;
            }
        }
        frame["ActualFreqHz"] = source.actual_freq_hz;
        frame["WaveType"] = source.wave_type;
        frame["Pinc"] = source.pinc;
        frame["GainQ15"] = source.gain_q15;
        frame["SamplesI16Base64"] = detail::encode_pcm(pcm.data(), pcm.size() * sizeof(int16_t));
        return samples;
    };

    uint32_t clips[2];
    if (bx71_hw_monitor_clips(hw_,clips)==0)
        header["DecimatorClipsSinceStart"]={clips[0],clips[1]};
    J reply = std::move(header);
    J peer;
    if (overlay) peer = reply;
    Wave primary = make_channel(reply, channel);
    if (!with_fft) {
        history = {};
        return reply.dump();
    }

    auto analyze = [&](J &frame, unsigned lane, Wave signal, const J &options) {
        return detail::append_bench_spectrum(frame, hw_, std::move(signal), st.sample_rate_hz, options,
                                             bench_window_, client.channel[lane],
                                             source_epoch_ + inputs_[lane].revision);
    };
    const unsigned other = 1 - channel;
    Wave secondary;
    if (overlay) secondary = make_channel(peer, other);
    try {
        // 两路均完成后才提交历史。计算只读旧状态，避免每帧复制两条功率谱。
        if (overlay) {
            auto a = analyze(reply, channel, std::move(primary), monitor_options(req, channel));
            auto b = analyze(peer, other, std::move(secondary), monitor_options(req, other));
            history = std::move(a);
            client.channel[other] = std::move(b);
        } else {
            history = analyze(reply, channel, std::move(primary), req);
        }
    } catch (const std::invalid_argument &error) {
        // 带宽改变可能使截止频率无效，仍然返回原始示波数据。
        history = {};
        reply["SpectrumError"] = error.what();
        if (overlay) {
            client.channel[other] = {};
            peer["SpectrumError"] = error.what();
        }
    } catch (...) {
        if (!overlay) history = {};
        throw;
    }
    if (overlay) reply["Peer"] = std::move(peer);
    return reply.dump();
}

} // namespace bx71
