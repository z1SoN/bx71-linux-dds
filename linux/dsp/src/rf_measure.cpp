#include "fabric.hpp"
#include "response_math.hpp"
#include "tone_plan.hpp"
#include <optional>
#include "rf_chirp.hpp"
#include "remix_rf_steps.hpp"
#include "remix_transfer.hpp"
#include "measure_math.hpp"

namespace bx71 {
namespace {
J log_band(bx71_hw_t *hw, const RfBand &band, int count, uint32_t route, const J &request,
           const RfObserver &observer, const RfProgress &progress, J *peer)
{
    const double scale = remix_rate/band.rate;
    J cfg{{"ChirpType",1},{"StartFrequencyHz",band.start*scale},{"StopFrequencyHz",band.stop*scale},
          {"DurationSeconds",.2},{"LevelDbfs",request.value("LevelDbfs",-6.)},{"OutputPoints",count},
          {"PhaseMode",2},{"ExtractHarmonics",false},{"InputFullScaleVoltageVrms",2.},
          {"OutputFullScaleVoltageVrms",2.},{"Pilot",{{"Enabled",false}}},
          {"Channels",{{"TrackFirst",true},{"LevelCh2Dbfs",-6.},{"DcCh1",0.},{"DcCh2",0.},
                       {"EqMode",0},{"EqTable",nullptr}}}};
    progress.report("preparing",band,0);
    // 不经过外部 JSON / Base64 接口。两路同频、同一份实际量化后的激励。
    const Wave drive = excitation(cfg,remix_rate,cfg.at("LevelDbfs").get<double>());
    const size_t count_pcm = drive.size() + 32;
    BandSignals signals(count_pcm, peer != nullptr);
    PairRecord record(count_pcm);
    J timing = J::object();
    {
        std::vector<int32_t> pcm(count_pcm);
        std::transform(drive.begin(),drive.end(),pcm.begin(),q31);
        progress.report("capture",band,count_pcm);
        bx71_sequence_t seq{uint32_t(count_pcm),band.divisor,route,0,0,1,pcm.data()};
        if (progress.pass) progress.pass->capture(record,hw,seq);
        else record.acquire(hw,seq);
        signals.decode(record,progress.pass,pcm.data());
        timing = record.timing();
        timing["Excitation"] = "DDR AWG";
        timing["DriveSeconds"] = drive.size()/band.rate;
    }
    progress.report("analysis",band,count_pcm);
    // 射频反卷积和输出频谱共用同一精度约定，禁止在精密模式内部隐式转成 float。
    sweep_dsp::FftLease lease(request.value("Precision",std::string("Precise"))=="Preview"
                              ? hw : nullptr);
    auto channels = analyze_chirp_pair(cfg,remix_rate,signals.reference,
                                       std::move(signals.primary),std::move(signals.secondary));
    auto describe = [&](const ChirpResponse &response, int lane) {
        const auto &ir = response.impulse;
        const auto &native = response.points;
        const int begin = std::clamp(response.delay-16-response.first,0,int(ir.size())-64);
        Wave excerpt(ir.begin()+begin,ir.begin()+begin+64);
        J observed{{"DelaySamples",response.delay},{"FractionalDelaySamples",response.fractional},
                   {"ImpulseStartSample",response.first+begin},{"BandLimitedImpulse",excerpt},
                   {"CaptureSamples",count_pcm},{"PeakImpulseValue",response.peak}};
        observed.update(timing);
        if (observer) {
            J meta = observed;
            meta["Mode"]="log"; meta["Config"]=cfg; meta["ResponsePoints"]=native;
            meta["Prepared"]=packed(drive); meta["Impulse"]=packed(ir);
            if (progress.pass) {
                // 观察器收到的也是算法实际使用的参考与响应，且始终保留 Q31。
                std::vector<int32_t> selected(2*count_pcm);
                for (size_t k=0; k<count_pcm; ++k) {
                    selected[2*k]=q31(signals.reference[k]);
                    selected[2*k+1]=record.raw[2*k+lane-1];
                }
                observer(selected,meta);
            } else observer(record.raw,meta);
        }
        J points=J::array();
        for (const auto &p : native) {
            const bool valid = p.at("IsValid") && p.at("Ch1GainDb").is_number() && p.at("MeasuredPhaseDeg").is_number();
            const double phase_deg = valid ? p.at("MeasuredPhaseDeg").get<double>() : 0;
            points.push_back({{"FrequencyHz",p.at("FrequencyHz").get<double>() / scale},{"SampleRateHz",band.rate},
                {"GainDb",valid ? p.at("Ch1GainDb") : J(nullptr)},{"UnwrappedPhaseDeg",valid ? J(phase_deg) : J(nullptr)},
                {"PhaseDeg",valid ? J(sweep_dsp::chirp_wrapped(phase_deg)) : J(nullptr)},{"Coherence",nullptr}});
        }
        observed["NativePoints"] = std::move(points);
        return observed;
    };
    J first = describe(channels[0],progress.pass ? progress.pass->response : 2);
    if (peer) *peer = describe(channels[1],2);
    return first;
}
} // namespace

// 对每路分别跟踪跨越 ±180° 的次数。没有相位的频点会切断该路的连续性。
static double unwrap_step(double previous, const J &point)
{
    if (!point.at("PhaseDeg").is_number()) return std::numeric_limits<double>::quiet_NaN();
    const double phase = point.at("PhaseDeg");
    return unwrap_degrees(previous, phase);
}

static J measure_one(bx71_hw_t *hw, const J &request, const RfObserver &observer, const RfProgress &progress,
                     J *peer = nullptr)
{
    const auto mode = request.value("Mode", std::string("log")),
               dut = request.value("Dut", std::string("direct"));
    const auto precision=request.value("Precision",std::string("Precise"));
    if (precision!="Precise" && precision!="Preview")
        throw std::invalid_argument("RF Precision must be Precise or Preview");
    const double start = request.value("StartHz", 1e6), stop = request.value("StopHz", 25e6);
    const J count_value = request.value("Points", J(81));
    if (!count_value.is_number_integer() || count_value < 2 || count_value > 201)
        throw std::invalid_argument("Points must be an integer in [2,201]");
    const int count = count_value.get<int>();
    if (dut != "direct" && dut != "delay8" && !(progress.pass && dut == "matrix"))
        throw std::invalid_argument("Invalid DUT or missing Routing");
    bx71_hw_caps_t caps{};
    if (!hw || bx71_hw_get_caps(hw, &caps) || !(caps.caps_flags & BX71_CAP_RF_LOOPBACK))
        throw std::runtime_error("RF digital loopback is unavailable on this backend");
    // 原版工作表比较两个实测输入。矩阵的参考是发生器，不能偷换成另一路 ADC。
    if (request.contains("PhaseEstimator") &&
        (mode!="stepped" || request.at("PhaseEstimator")!="Worksheet" || (progress.pass && !progress.pass->reference)))
        throw std::invalid_argument("PhaseEstimator Worksheet requires stepped mode and an input reference");
    const auto bands = rf_bands(start, stop);
    const uint32_t route = dut == "matrix" ? BX71_SEQ_FIXTURE : dut == "direct" ? 0u : BX71_RF_DELAY8_HALF;
    J result;
    if (mode == "transfer") {
        result = remix_transfer(hw, request, start, stop, count, route, progress, peer);
    } else {
        if (mode != "log" && mode != "stepped")
            throw std::invalid_argument("Mode must be log, stepped or transfer");
        double level = request.value("LevelDbfs", -6.);
        if (!(level >= -60 && level <= 0)) throw std::invalid_argument("LevelDbfs must be between -60 and 0");
        if (progress.total) progress.total(count);
        result = {{"Points", J::array()},
                  {"Bands", J::array()},
                  {"DelaySamples", nullptr},
                  {"SampleRateHz", bands.size() == 1 ? J(bands[0].rate) : J(nullptr)},
                  {"CoreSampleRateHz", remix_rate},
                  {"CaptureSamples", 0},
                  {"Algorithm", mode == "log" ? "ContinuousSweepAnalyzer.AnalyzeDeconvolution"
                                              : "FrequencyResponseSweeper.PcmFlatRms"}};
        if (peer) *peer = result;
        // Use an integer stride on Remix's >=20-point native grid.
        const int stride = std::max(1, int(std::ceil(19.0 / (count - 1))));
        const int divisions = (count - 1) * stride;
        int total = 0;
        for (size_t j = 0; j < bands.size(); ++j) {
            const auto &b = bands[j];
            J info{{"StartHz", b.start},   {"StopHz", b.stop},    {"SampleRateHz", b.rate},
                   {"Divisor", b.divisor}, {"CaptureSamples", 0}, {"DelaySamples", nullptr},
                   {"PointCount", 0}};
            J native, second_native, second_info;
            if (mode == "log") {
                J second_log;
                J log = log_band(hw, b, divisions + 1, route, request, observer, progress, peer ? &second_log : nullptr);
                if (peer) {
                    second_native = std::move(second_log["NativePoints"]);
                    second_log.erase("NativePoints");
                    second_info = info;
                    second_info.update(second_log);
                    if (bands.size()==1) peer->update(second_log);
                }
                native = std::move(log["NativePoints"]);
                log.erase("NativePoints");
                info.update(log);
                if (bands.size() == 1) result.update(log);
            }
            double previous = std::numeric_limits<double>::quiet_NaN();
            double second_previous = previous;
            std::optional<TonePlan> tones;
            auto local=progress;
            size_t cursor=0;
            if(mode=="stepped") {
                tones.emplace(b,start,stop,count,j,bands.size(),route & (BX71_RF_DELAY8_HALF | BX71_SEQ_FIXTURE));
                local.tones=&*tones;
            }
            int captured = info.at("CaptureSamples");
            for (int i = 0; i < count; ++i) {
                const int coord = i * static_cast<int>(bands.size());
                if (size_t(std::min(coord / (count - 1), int(bands.size()) - 1)) != j) continue;
                J p;
                if (mode == "log") {
                    const int index = (coord - int(j) * (count - 1)) * stride;
                    p = std::move(native.at(index));
                    if (peer) (*peer)["Points"].push_back(std::move(second_native.at(index)));
                } else {
                    J second;
                    while (cursor<tones->end[i]) {
                        const double hz=tones->hz[cursor++];
                        p = remix_step(hw, b, hz, route, request, observer, local,
                                       peer ? &second : nullptr);
                        captured += p.at("CaptureSamples").get<int>();
                        previous = unwrap_step(previous, p);
                        if (peer) second_previous = unwrap_step(second_previous, second);
                    }
                    p["UnwrappedPhaseDeg"] = std::isfinite(previous) ? J(previous) : J(nullptr);
                    if (peer) {
                        second["UnwrappedPhaseDeg"] =
                            std::isfinite(second_previous) ? J(second_previous) : J(nullptr);
                        (*peer)["Points"].push_back(std::move(second));
                    }
                }
                result["Points"].push_back(std::move(p));
                if (progress.point) progress.point(result["Points"].back());
                info["PointCount"] = info["PointCount"].get<int>() + 1;
            }
            info["CaptureSamples"] = captured;
            total += captured;
            if (peer) {
                if (mode == "stepped") second_info = info;
                second_info["PointCount"] = info.at("PointCount");
                second_info["CaptureSamples"] = captured;
                (*peer)["Bands"].push_back(std::move(second_info));
            }
            result["Bands"].push_back(std::move(info));
        }
        result["CaptureSamples"] = total;
    }
    {
        result["Unified"] = true;
        result["PairBits"] = 32;
        result["TimebaseHz"] = BX71_RF_SAMPLE_RATE_HZ;
        result["Excitation"] = mode == "stepped" ? "NCO" : mode == "transfer" ? "PRBS" : "DDR AWG";
        result["RmsIq96"] = mode == "stepped";
    }
    if (mode!="stepped") {
        result["Precision"]=precision;
        result["SpectrumBackend"]=precision=="Precise" ? "CPU-FP64" : "CPU-FP32";
    }
    result["Mode"] = mode;
    if (request.contains("PhaseEstimator")) result["PhaseEstimator"]=request.at("PhaseEstimator");
    result["Dut"] = dut;
    result["Backend"] = caps.caps_flags & BX71_CAP_SIMULATED ? "SIM" : "PL";
    return result;
}

J measure_rf_observed(bx71_hw_t *hw, const J &req, const RfObserver &observer, const RfProgress &progress)
{
    if (!req.contains("Routing")) return measure_one(hw, req, observer, progress);
    const J &r = req.at("Routing");
    if (!r.is_object()) throw std::invalid_argument("Routing must be an object");
    const bool matrix = r.value("Matrix", false);
    auto id = [&](const char *key, int fallback, int min) {
        auto v = r.value(key, J(fallback));
        if (!v.is_number_integer() || v < min || v > 2)
            throw std::invalid_argument(std::string("Invalid ") + key);
        return v.get<int>();
    };
    const int output = id("Output", 1, 1), ref = id("Reference", matrix ? 0 : 1, 0),
              resp = id("Response", matrix ? 0 : 2, 0);
    if ((matrix && (ref || resp)) || (ref && (!resp || resp == ref)))
        throw std::invalid_argument(
            "Use generator reference for both responses; IN reference must differ from response");
    const int passes = matrix ? 2 : 1;
    J result, curves = J::array();
    int64_t captures = 0;
    // 一列等于一次输出激励。三种模式均在当前频段直接算完两路，按列发布曲线。
    const bool both = resp == 0;
    for (int col = 0; col < passes; ++col) {
        RfPairPass pass(matrix ? col + 1 : output, ref, resp ? resp : 1);
        auto add_trace = [&](int response, J points, J bands, J delay) {
            const auto path = "H" + std::to_string(response) + std::to_string(pass.output);
            J item{{"Output", pass.output}, {"Reference", ref}, {"Response", response}, {"Path", path}};
            item["Points"] = std::move(points);
            item["Bands"] = std::move(bands);
            item["DelaySamples"] = std::move(delay);
            curves.push_back(std::move(item));
        };

        RfProgress cb = progress;
        cb.pass = &pass;
        if (!curves.empty()) {
            cb.point = {};
            cb.total = {};
        }
        checkpoint();
        J second;
        J trace = measure_one(hw, req, observer, cb, both ? &second : nullptr);
        captures += trace.at("CaptureSamples").get<int64_t>();
        if (curves.empty()) result = trace;
        add_trace(pass.response, std::move(trace["Points"]), std::move(trace["Bands"]), trace.at("DelaySamples"));
        if (both) add_trace(2, std::move(second["Points"]), std::move(second["Bands"]), second.at("DelaySamples"));
    }
    result["CaptureSamples"] = captures;
    result["Routing"] = {
        {"Matrix", matrix}, {"Output", matrix ? 0 : output}, {"Reference", ref}, {"Response", resp}};
    result["Passes"] = passes;
    result["Traces"] = std::move(curves);
    return result;
}

J measure_rf(bx71_hw_t *hw, const J &request)
{
    return measure_rf_observed(hw, request, {});
}
} // namespace bx71
