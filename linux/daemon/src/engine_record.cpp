// io_capture 读取监视流，io_record 重启后从首对开始，io_sequence 使用独立时基。
// 硬件和 SIM 共用下面的请求转换与结果封装，原始数据始终按 X、Y 交错。
#include "bx71_engine_internal.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace bx71 {
namespace {

// 每个播放字占一个有符号 Q1.31。双路交错共用同一块 RAM，正满量程需削到 INT32_MAX。
std::vector<int32_t> parse_waveforms(const J &a, unsigned n)
{
    if (!a.is_array() || a.empty() || a.size() > 2 || (a.size() == 2 && n > BX71_RF_MAX_SAMPLES / 2)) {
        throw std::invalid_argument("AWG needs 1 x 16384 or 2 x 8192 samples at most");
    }
    std::vector<int32_t> playback(a.size() * n);
    for (size_t ch = 0; ch < a.size(); ++ch) {
        if (!a[ch].is_array() || a[ch].size() != n) {
            throw std::invalid_argument("Waveform length mismatch");
        }
        for (size_t i = 0; i < n; ++i) {
            const double v = a[ch][i].get<double>();
            if (!(v >= -1.0 && v <= 1.0)) {
                throw std::invalid_argument("AWG exceeds full scale");
            }
            playback[i * a.size() + ch] = int32_t(std::llround(std::min(2147483647.0, v * 2147483648.0)));
        }
    }
    return playback;
}

void capture_sequence(bx71_hw_t *hw, const J &req, unsigned n, int32_t *xy, J &reply)
{
    const auto kind = req.value("Kind", std::string("live"));
    const auto d = req.value("Divisor", J(1));
    const double ms = req.value("SettlingMs", 0.0);
    if (!d.is_number_integer() || d < 1 || d > BX71_RF_SAMPLE_RATE_HZ || !(ms >= 0.0 && ms <= 10000.0) ||
        n > BX71_RF_MAX_SAMPLES) {
        throw std::invalid_argument("Invalid clock, settling time or sample count");
    }
    std::vector<int32_t> playback;
    unsigned mode = BX71_SEQ_INDEPENDENT;
    if (kind == "live") {
        mode |= BX71_SEQ_LIVE;
    } else if (kind == "prbs") {
        mode |= BX71_RF_PRBS;
    } else if (kind == "tone") {
        mode = BX71_SEQ_TONE;
    } else if (kind == "awg") {
        playback = parse_waveforms(req.at("Waveforms"), n);
        if (playback.size() == 2 * n) mode |= BX71_SEQ_STEREO;
    } else {
        throw std::invalid_argument("Expected live, prbs, tone or awg");
    }

    if (req.value("RisingEdge", false)) {
        if (kind != "live") {
            throw std::invalid_argument("RisingEdge applies to live only");
        }
        mode |= BX71_SEQ_RISING;
        const int lane = req.value("TriggerChannel", 1);
        if (lane < 1 || lane > 2) {
            throw std::invalid_argument("TriggerChannel must be 1 or 2");
        }
        if (lane == 2) mode |= BX71_SEQ_TRIGGER2;
    }

    bx71_sequence_t seq{n,
                        d.get<unsigned>(),
                        mode,
                        uint32_t(std::llround(ms * (BX71_RF_SAMPLE_RATE_HZ / 1000.0))),
                        req.value("FrequencyHz", 100000.0),
                        req.value("Gain", 0.5),
                        playback.data()};
    bx71_integrals_t sums{};
    if (bx71_hw_sequence(hw, &seq, xy, &sums)) {
        throw std::runtime_error(bx71_hw_last_error(hw));
    }
    reply["SampleRateHz"] = double(BX71_RF_SAMPLE_RATE_HZ) / seq.divisor;
    reply["Decimation"] = seq.divisor;
    reply["FirstTick"] = sums.first_tick;
    reply["LastTick"] = sums.last_tick;
    reply["TimebaseHz"] = BX71_RF_SAMPLE_RATE_HZ;
    reply["Kind"] = kind;
    reply["RawMeters"] = J::array();
    for (unsigned k = 0; k < 2; ++k) {
        reply["RawMeters"].push_back({{"Min", sums.minimum[k]},
                                      {"Max", sums.maximum[k]},
                                      {"DC", sums.sum[k] / n},
                                      {"RmsFs", std::sqrt(sums.power[k] / n)},
                                      {"I", sums.i[k]},
                                      {"Q", sums.q[k]}});
    }
}

} // namespace

void Engine::capture_io_locked(const std::string &op, const J &req, const bx71_io_t &cfg, J &reply)
{
    const auto count = req.value("Samples", J(2048));
    if (!count.is_number_integer() || count < 64 || count > BX71_HW_MAX_CAP_SAMPLES) {
        throw std::invalid_argument("Expected 64..32768 stereo samples");
    }
    const unsigned n = count.get<unsigned>();
    std::vector<int32_t> xy(2 * n);
    bx71_capture_info_t info{};
    const bool sequenced = (op == "io_sequence");

    if (sequenced) {
        capture_sequence(hw_, req, n, xy.data(), reply);
    } else {
        if (op == "io_record" && bx71_hw_io_set(hw_, &cfg, 0)) {
            throw std::runtime_error(bx71_hw_last_error(hw_));
        }
        if (bx71_hw_io_capture(hw_, xy.data(), n, &info)) {
            throw std::runtime_error(bx71_hw_last_error(hw_));
        }
    }

    if (op == "io_record" && (info.first_sample || info.skipped)) {
        throw std::runtime_error("Lost beginning of armed paired record");
    }
    reply["RecordMode"] = sequenced ? "Sequenced" : (op == "io_record" ? "Armed" : "Monitor");

    const bool analyze = req.value("BenchSpectrum", false);
    J data = J::array(), spectra = J::array();
    for (const auto &in : inputs_) {
        Wave signal(n);
        for (unsigned k = 0; k < n; ++k) signal[k] = in.level(xy[2*k + in.source]);
        data.push_back(packed(signal));
        if (!analyze) continue;

        // 同一份校准样本供波形、表头和各精度的频谱使用。
        J frame = {{"NativeQ31", true}};
        detail::append_bench_spectrum(frame, hw_, std::move(signal), reply.at("SampleRateHz").get<double>(),
                                      req, bench_window_, {}, 0);
        spectra.push_back(std::move(frame));
    }
    if (analyze) reply["Spectra"] = std::move(spectra);
    reply["ChannelsFsBase64"] = std::move(data);
    reply["SampleCount"] = n;
    reply["StreamId"] = info.stream_id;
    reply["FirstSample"] = info.first_sample;
    reply["SkippedSamples"] = info.skipped;
    uint32_t clips[2];
    if (!sequenced && bx71_hw_monitor_clips(hw_,clips)==0)
        reply["DecimatorClipsSinceStart"]={clips[0],clips[1]};
    reply["RawQ31Base64"] = detail::encode_pcm(xy.data(), xy.size() * sizeof(int32_t));
}

} // namespace bx71
