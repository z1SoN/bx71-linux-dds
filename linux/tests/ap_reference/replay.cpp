#include "../pcm_fixture.hpp"
// 读取与 AP 原版进程相同的小端 PCM。数值计算走实际 BX71 内核，探针只做输入和结果转换。
#include "bx71_engine_internal.hpp"
#include "rf_measure.hpp"
#include <cstring>
#include "remix_transfer.hpp"
#include "../../dsp/src/interchannel_phase.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

namespace fs = std::filesystem;
using namespace bx71;

template<class T>
std::vector<T> input(const fs::path &file)
{
    const size_t bytes = fs::file_size(file);
    if (bytes % sizeof(T)) throw std::runtime_error("Truncated PCM");
    std::vector<T> data(bytes / sizeof(T));
    if (!std::ifstream(file, std::ios::binary).read(reinterpret_cast<char *>(data.data()), bytes))
        throw std::runtime_error("Cannot read PCM");
    return data;
}

void write_wave(const fs::path &file, const Wave &data)
{
    if (!std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char *>(data.data()),
                                                    data.size() * sizeof(double)))
        throw std::runtime_error("Cannot write " + file.string());
}

static void replay(bx71_hw_t *hw, const fs::path &root, const std::string &line)
{
    std::istringstream request(line);
    std::string mode, name;
    request >> mode >> name;
    const auto src = root / (name + ".input");
    if (mode == "fft" || mode == "monitor") {
        size_t n;
        std::string ap, window;
        double rate=48000.;
        request >> n;
        if (mode=="monitor") request >> rate;
        request >> ap;
        unsigned averages=1,reset=1;
        if(mode=="monitor") request >> averages >> reset;
        std::getline(request >> std::ws, window);
        auto samples = input<double>(src);
        if (samples.size() != n) throw std::runtime_error("FFT length");
        // 参考输入原本就是 FS，与板端使用同一分析入口。
        J result{{"NativeQ31", true}};
        std::unique_ptr<BenchWindow> cache;
        static BenchChannel history;
        if (reset) history={};
        history=detail::append_bench_spectrum(result, hw, std::move(samples), rate,
                                      J{{"Window", window}, {"MonitorPath", true}, {"IncludeLinear",true},{"Precision","Precise"},{"Averages",averages}}, cache, history, 0);
        write_wave(root / (name + ".bx.linear"), wave(result.at("SpectrumLinearBase64")));
        write_wave(root / (name + ".bx.window"), cache->weights);
        write_wave(root / (name + ".bx.db"), wave(result.at("SpectrumDbfsBase64")));
        std::ofstream(root / (name + ".bx.json")) << J{{"BinHz",result.at("BinHz")}}.dump();
    } else if (mode == "phase") {
        auto pcm = input<uint32_t>(src);
        const auto r = interchannel_phase(fixture_q31(pcm).data(), pcm.size(), 1);
        write_wave(root / (name + ".bx.phase"), {r.reference_bin,r.response_bin,r.degrees});
    } else if (mode == "tf" || mode == "tf32") {
        J curves;
        for (auto kind : {"H1", "H2", "MagnitudeOnly"}) {
            if (mode == "tf32")
                curves[kind] = remix_transfer_q31(hw, input<int32_t>(src), 48000, 20, 20000, 201, kind, std::string(kind)=="H1");
            else
                curves[kind] = remix_transfer_q31(hw, fixture_q31(input<uint32_t>(src)), 48000, 20, 20000, 201, kind, std::string(kind)=="H1");
        }
        std::ofstream(root / (name + ".bx.json")) << curves.dump();
    } else if (mode == "filter") {
        std::string kind;
        double cutoff;
        request >> kind >> cutoff;
        const bool hp = kind == "Highpass";
        Wave signal(16384);
        signal[0] = 1.;
        path_filters(signal, 48000, J{{"HighPassHz", hp ? cutoff : 0.}, {"LowPassHz", hp ? 0. : cutoff},
                     {"Ch1HighPassEnabled", hp}, {"Ch1LowPassEnabled", !hp}, {"Weighting", 0},
                     {"HighPassType", 0}, {"LowPassType", 0}, {"ApAcPreset", false}}, false);
        write_wave(root / (name + ".bx.impulse"), signal);
    } else if (mode == "sweep") {
        double low, high;
        request >> low >> high;
        Wave reference=input<double>(root/(name+".reference.f64"));
        Wave recorded=input<double>(root/(name+".record.f64"));
        // 服务在测量入口扣除起点前 10 ms 的均值。原版 FullAnalysis 的输入已经扣过，
        // 此处补等长零前缀，让传给两个反卷积内核的数据保持相同。
        recorded.insert(recorded.begin(),480,0.);
        J cfg{{"ChirpType",1},{"StartFrequencyHz",low},{"StopFrequencyHz",high},
              {"DurationSeconds",.35},{"LevelDbfs",-20.0},{"OutputPoints",0},{"PhaseMode",2},
              {"ExtractHarmonics",false},{"LogChirpDcPrefixSamples",480},{"Channels",{{"EqMode",0}}}};
        auto result=fw_measure({{"Config",cfg},{"SampleRate",48000},
                    {"Primary",{{"Reference",packed(reference)},{"Recorded",packed(recorded)}}}});
        std::ofstream(root/(name+".bx.json")) << result.at("Primary").dump();
    } else if (mode == "chirp") {
        int kind;
        request >> kind;
        const auto spec = input<double>(src);
        if (spec.size()!=6) throw std::runtime_error("Chirp parameters");
        J cfg{{"ChirpType",kind}, {"StartFrequencyHz",spec[3]}, {"StopFrequencyHz",spec[4]},
              {"DurationSeconds",spec[2]}, {"LevelDbfs",0.0}, {"Pilot",{{"Enabled",false}}},
              {"Channels",{{"TrackFirst",true},{"DcCh1",0.0},{"EqMode",0}}}};
        const auto prepared = fw_prepare({{"Config",cfg},{"InputRate",int(spec[0])},
            {"OutputRate",int(spec[0])},{"OutputCh1",true},{"OutputCh2",false}});
        write_wave(root / (name + ".bx.signal"), wave(prepared.at("Output").at("Left")));
    } else throw std::invalid_argument("Unknown case");
}

// 两次走实际 SIM 采集入口。检查两个估计器拿到的每一个字节和相位以外的所有结果。
static void capture_steps(bx71_hw_t *hw, const fs::path &root)
{
    std::ofstream list(root/"steps.txt");
    unsigned serial=0;
    for (auto dut : {"direct","delay8"}) for (bool wide : {false,true}) {
        J req{{"Mode","stepped"},{"Dut",dut},{"StartHz",wide ? .1 : 1e6},{"StopHz",25e6},{"Points",wide ? 13 : 5}};
        std::vector<J> readings;
        const auto first=serial;
        measure_rf_observed(hw,req,[&](RfPcmView pcm,const J &meta) {
            const auto name="step-"+std::to_string(serial++);
            if (pcm.bits!=32 || !std::ofstream(root/(name+".input"),std::ios::binary)
                .write(static_cast<const char *>(pcm.data),pcm.bytes)) throw std::runtime_error("Missing Q31 step");
            list << "phase32 " << name << '\n';
            readings.push_back(meta.at("Point"));
        });
        req["PhaseEstimator"]="Worksheet";
        size_t i=0;
        measure_rf_observed(hw,req,[&](RfPcmView pcm,const J &meta) {
            const auto name="step-"+std::to_string(first+i);
            const auto saved=input<int32_t>(root/(name+".input"));
            if (pcm.bits!=32 || saved.size()*sizeof(int32_t)!=pcm.bytes ||
                std::memcmp(pcm.data,saved.data(),pcm.bytes)) throw std::runtime_error("Changed step PCM");
            auto point=meta.at("Point");
            const auto worksheet=point.at("PhaseDeg");
            const auto &fast=readings.at(i++);
            point["PhaseDeg"]=fast.at("PhaseDeg");
            if (point!=fast) throw std::runtime_error("Phase estimator changed another reading");
            std::ofstream(root/(name+".bx.json")) << J{{"Worksheet",worksheet},{"LockIn",fast.at("PhaseDeg")},
                                                        {"Hz",fast.at("FrequencyHz")}}.dump();
        });
        if (i!=readings.size()) throw std::runtime_error("Missing step");
    }
}

int main(int argc, char **argv)
{
    if (argc!=2 && !(argc==3 && std::string(argv[2])=="--steps")) return 2;
    Engine engine(BX71_HW_MODE_SIM);
    if (!engine.is_open()) return 2;
    fs::path root(argv[1]);
    if (argc==3) {
        try { capture_steps(engine.hw(),root); return 0; }
        catch (const std::exception &e) { std::cerr << e.what() << '\n'; return 1; }
    }
    std::ifstream cases(root / "cases.txt");
    std::string line;
    int failed = 0, count = 0;
    while (std::getline(cases, line)) {
        ++count;
        try { replay(engine.hw(), root, line); }
        catch (const std::exception &e) { ++failed; std::cerr << line << " " << e.what() << "\n"; }
    }
    return failed || !count ? 1 : 0;
}
