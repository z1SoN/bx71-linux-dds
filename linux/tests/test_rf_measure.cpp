#include "pcm_fixture.hpp"
#include "rf_measure.hpp"
#include "fw.hpp"
#include "bx71_engine.hpp"
#include "../dsp/src/measure_math.hpp"
#include "../libbx71_hw/src/bx71_hw_internal.h"
#include <cmath>
#include <complex>
#include <iostream>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <stdexcept>

using J = nlohmann::json;
constexpr double pi = 3.14159265358979323846;
static bx71_hw_t *active_hw;
void test_rf_progress(bx71::Engine &engine);

void check(bool pass, const char *message)
{
    if (!pass) throw std::runtime_error(message);
}

struct Error {
    double gain = 0, phase = 0;
    void compare(const J &pt, std::complex<double> expected)
    {
        gain = std::max(gain, std::abs(pt.at("GainDb").get<double>() - 20*std::log10(std::abs(expected))));
        phase = std::max(phase, std::abs(std::remainder(pt.at("PhaseDeg").get<double>() -
                                                         std::arg(expected)*180/pi, 360.)));
    }
};

void test_routes(bx71_hw_t *hw)
{
    const auto across = bx71::measure_rf(hw, {{"Mode","stepped"}, {"Dut","delay8"},
                                               {"StartHz",10.}, {"StopHz",25e6}, {"Points",5}});
    check(across.at("Bands").size() == 5 && across.at("Points").size() == 5,
          "one display point per band");
    check(std::abs(across.at("Points").back().at("UnwrappedPhaseDeg").get<double>() + 720.) < .1,
          "isolated last band lost its phase reference");
    for (int count : {2, 5, 13}) {
        const auto sparse = bx71::measure_rf(hw, {{"Mode","stepped"}, {"Dut","delay8"}, {"Points",count}});
        const auto &points = sparse.at("Points");
        check(points.size() == size_t(count), "intermediate tones leaked to the display");
        for (const auto &point : points) {
            const double expected = -2880. * point.at("FrequencyHz").get<double>() / 1e8;
            check(std::abs(point.at("UnwrappedPhaseDeg").get<double>() - expected) < .1,
                  "sparse stepped phase lost a turn");
        }
    }
    for (std::string mode : {"log","stepped","transfer"}) {
        for (std::string route : {"direct","delay8"}) {
            J result = bx71::measure_rf(hw, {{"Mode",mode}, {"Dut",route}});
            const auto &points = result.at("Points");
            check(points.size() == 81 && points.back().at("FrequencyHz") == 25000000, "25 MHz endpoint");
            check(result.at("Backend") == "SIM" && result.at("SampleRateHz") == 100000000, "capture metadata");
            bool delayed = route == "delay8";
            Error e;
            for (const J &p : points) {
                const double w = 2*pi*p.at("FrequencyHz").get<double>() / 1e8;
                e.compare(p, std::polar(delayed ? 0.5 : 1., delayed ? -8*w : 0.));
                if (mode == "transfer") check(p.at("Coherence").get<double>() > .998, "coherence of loopback");
                else check(p.at("Coherence").is_null(), "single-frame coherence must be null");
            }
            std::cout << mode << " " << route << ": max magnitude error " << e.gain
                      << " dB, phase error " << e.phase << " degrees\n";
            check(e.gain < .09 && e.phase < .6, "complex frequency response");
            check(std::abs(points.back().at("UnwrappedPhaseDeg").get<double>() +
                           (delayed ? 720. : 0.)) < .6, "phase winding at 25 MHz");
            if (mode == "stepped") check(result.at("DelaySamples").is_null(), "stepped delay ambiguity");
            else {
                check(result.at("DelaySamples") == (delayed ? 8 : 0), "measured IR lag");
                check(result.at(mode=="log" ? "BandLimitedImpulse" : "ImpulseResponse").size() == 64, "IR excerpt");
            }
        }
    }
    J one = bx71::measure_rf(hw, {{"Mode","transfer"}, {"WelchFrames",1}});
    check(one.at("Frames") == 1 && one.at("Points")[0].at("Coherence").is_null(), "single Welch frame");
    for (std::string mode:{"log","stepped"}) {
        J wide=bx71::measure_rf(hw,{{"Mode",mode},{"StartHz",.1},{"StopHz",25e6},{"Points",25},{"Dut","delay8"}});
        check(wide.at("SampleRateHz").is_null() && wide.at("DelaySamples").is_null(),"mixed clock metadata");
        check(wide.at("Points").size()==25,"multi-band display grid");
        double previous_edge=.1;
        for (const auto &b : wide.at("Bands")) {
            check(b.at("StartHz")==previous_edge && b.at("SampleRateHz").get<double>()>=4*b.at("StopHz").get<double>(),
                  "band gap or out-of-passband endpoint");
            previous_edge=b.at("StopHz");
        }
        check(previous_edge==25e6 && std::abs(wide.at("Points")[0].at("FrequencyHz").get<double>()-.1)<1e-8
              && wide.at("Points").back().at("FrequencyHz")==25e6,"full-span endpoints");
        Error error;
        for (const auto &p : wide.at("Points")) {
            const double w=2*pi*p.at("FrequencyHz").get<double>()/p.at("SampleRateHz").get<double>();
            error.compare(p,std::polar(.5,-8*w));
        }
        check(error.gain<.08 && error.phase<.6,"full-span sample-domain DUT response");
    }
    for (const J &request : std::vector<J>{
        {{"Points",3.5}}, {{"StartHz",0.01}}, {{"StopHz",25.1e6}}, {{"Mode","transfer"},{"WelchFrames",8}},
        {{"Mode","log"},{"LevelDbfs",1.}}, {{"Mode","stepped"},{"Dut","unknown"}}}) {
        bool rejected = false;
        try { bx71::measure_rf(hw, request); } catch (const std::invalid_argument &) { rejected = true; }
        check(rejected, "invalid request accepted");
    }
}

void test_phase_reference()
{
    auto channel = [](const Wave &degrees) {
        J rows = J::array();
        for (double phase : degrees)
            rows.push_back({{"FrequencyHz", rows.size()+1}, {"MeasuredPhaseDeg", phase}});
        return J{{"ResponsePoints", rows}};
    };
    for (double start : {-340., -180., 180., 340.}) {
        J request{{"Settings",J::object()}, {"Primary",channel({0,0,0})},
                  {"Secondary",channel({start, start-45, start-400})}};
        auto phases = fw_present(request).at("Phases");
        const Wave delta = wave(phases.at("RelativeToCh1").at("Channel2").at("Y"));
        const double first = start == -340 ? 20 : start == 340 ? -20 : start;
        check(delta == Wave{first, first-45, first-400}, "APx Difference must shift the whole trace once");
        check(wave(phases.at("Unwrapped").at("Channel2").at("Y"))[0] == start, "absolute phase shifted");
    }
}

uint32_t pair_word(int x, int y)
{
    return static_cast<uint16_t>(x) | (uint32_t(static_cast<uint16_t>(y)) << 16);
}

void test_welch_replay(bx71_hw_t *hw)
{
    std::mt19937 random(12345);
    std::vector<int> ref(16384);
    std::vector<uint32_t> xy(ref.size());
    for (int &x : ref) x = (random() & 1) ? 8192 : -8192;
    for (size_t i = 0; i < xy.size(); ++i) {
        const int y = (i >= 3 ? ref[i-3]/2 : 0) + (i >= 5 ? ref[i-5]/4 : 0);
        xy[i] = pair_word(ref[i], y);
    }
    J fir = bx71::remix_transfer_q31(hw, fixture_q31(xy), 1e8, 1e6, 25e6, 81, "H1");
    Error e;
    for (const auto &p : fir.at("Points")) {
        const double w = 2*pi*p.at("FrequencyHz").get<double>() / 1e8;
        e.compare(p, std::polar(.5, -3*w) + std::polar(.25, -5*w));
    }
    check(e.gain < .08 && e.phase < .6, "two-tap FIR replay");
    for (size_t i = 0; i < xy.size(); ++i) xy[i] = pair_word(ref[i], (random()&1) ? 8192 : -8192);
    J uncorrelated = bx71::remix_transfer_q31(hw, fixture_q31(xy), 1e8, 1e6, 25e6, 81, "H1");
    check(uncorrelated.at("DelaySamples").is_null(), "independent signals produced a spurious delay");
    double coherence_sum = 0;
    for (const auto &p : uncorrelated.at("Points")) coherence_sum += p.at("Coherence").get<double>();
    check(coherence_sum / 81 < .35, "independent signals produced high coherence");
    std::cout << "FIR replay: max magnitude error " << e.gain << " dB, phase error " << e.phase
              << " degrees; mean coherence of independent channels " << coherence_sum/81 << "\n";
    for (bool missing_reference : {true, false}) {
        for (size_t i = 0; i < xy.size(); ++i)
            xy[i] = missing_reference ? pair_word(0, ref[i]) : pair_word(ref[i], 0);
        J silent = bx71::remix_transfer_q31(hw, fixture_q31(xy), 1e8, 1e6, 25e6, 2, "H1");
        check(silent.at("DelaySamples").is_null(), "undefined IR");
        for (const auto &p : silent.at("Points"))
            check((missing_reference ? p.at("Coherence").is_null() : p.at("Coherence")==0.) && p.at("GainDb").is_null() &&
                  p.at("PhaseDeg").is_null(), "undefined transfer estimate");
    }
}

void export_replay(bx71_hw_t *hw,const std::filesystem::path &dir)
{
    std::filesystem::create_directories(dir);
    int file=0;
    std::string source="SIM digital loopback";
    // 记录和结果共享同一个索引。读端必须按每路原始位宽解码。
    auto observe=[&](bx71::RfPcmView xy,J meta) {
        meta["FixtureSource"]=source;
        meta["PcmBits"]=xy.bits;
        auto stem=dir/std::to_string(file++);
        std::ofstream(stem.string()+".json") << meta.dump();
        std::ofstream(stem.string()+".xy",std::ios::binary).write(
            static_cast<const char *>(xy.data),xy.bytes);
    };
    for (std::string m:{"log","stepped"}) {
        for (std::string dut:{"direct","delay8"}) {
            source = "SIM digital loopback " + dut;
            bx71::measure_rf_observed(hw,{{"Mode",m},{"Dut",dut},{"Points",5}},observe);
            bx71::measure_rf_observed(hw,{{"Mode",m},{"StartHz",.1},{"StopHz",25e6},{"Dut",dut},{"Points",13}},observe);
        }
    }
    // Independent, test-only signal chain: two-tap filtering gives a
    // non-flat magnitude and nonlinear phase. DC separates RMS from lock-in.
    auto ops=*hw->ops;
    bx71_hw_t replay=*hw;
    replay.ops=&ops;
    // 在真实 Q31 序列入口注入独立双抽头响应，同步重算响应通道的功率和 I/Q。
    ops.sequence=[](bx71_hw_t *,const bx71_sequence_t *s,int32_t *xy,bx71_integrals_t *stats) {
        int rc=active_hw->ops->sequence(active_hw,s,xy,stats);
        if (rc) return rc;
        int32_t history[8]={};
        stats->power[1]=stats->sum[1]=stats->i[1]=stats->q[1]=0;
        double phase=std::atan2(stats->first_i,stats->first_q);
        for (uint32_t i=0;i<s->count;++i) {
            int32_t y=1800*65536+history[(i+5)%8]/2+history[(i+3)%8]/4;
            history[i%8]=xy[2*i];
            xy[2*i+1]=y;
            const double v=std::ldexp(double(y),-31);
            stats->power[1]+=v*v;
            stats->sum[1]+=v;
            stats->i[1]+=s->gain*std::sin(phase)*v;
            stats->q[1]+=s->gain*std::cos(phase)*v;
            if (!i || v<stats->minimum[1]) stats->minimum[1]=v;
            if (!i || v>stats->maximum[1]) stats->maximum[1]=v;
            phase+=2*pi*s->frequency_hz*s->divisor/BX71_RF_SAMPLE_RATE_HZ;
        }
        return 0;
    };
    source="Independent FIR tap[3]=1/2 tap[5]=1/4 with +1800 LSB DC";
    bx71::measure_rf_observed(&replay,{{"Mode","log"},{"Points",23}},observe);
    for (std::string settling:{"none","average","flat"})
        bx71::measure_rf_observed(&replay,{{"Mode","stepped"},{"Points",5},
            {"SettlingAlgorithm",settling},{"LevelDbfs",-12.}},observe);
    std::cout << "Exported " << file << " paired records for the executable Remix oracle\n";
}

// 用直接求和独立检查混合基、二次幂和 Bluestein 的交界。往返相等不能发现同方向的频格置换。
static void test_fft_grid()
{
    std::mt19937 rng(40737);
    std::uniform_real_distribution<double> sample(-.8,.8);
    for (int n : {3,7,11,13,17,45,77,97,256,1001,2881,5120,10240,12288,20020}) {
        sweep_dsp::Spectrum data(n);
        for (auto &x:data) x={sample(rng),sample(rng)};
        const auto original=data;
        sweep_dsp::transform(data);
        for (int k : {0,1,n/4,n/2,n-1}) {
            std::complex<double> expected{};
            for (int j=0;j<n;++j)
                expected+=original[j]*std::polar(1.,-2*pi*((int64_t(j)*k)%n)/n);
            check(std::abs(data[k]-expected)/n<1e-12,"FFT frequency grid mismatch");
        }
        sweep_dsp::transform(data,true);
        for(int j=0;j<n;++j)
            check(std::abs(data[j]-original[j])<1e-11,"FFT inverse normalization mismatch");
    }
}

static void test_ac_gap()
{
    constexpr uint32_t step = 8589935; // approximately 100 kHz at 50 MS/s
    constexpr size_t block=32768;
    for (size_t gap : {517u, 99991u, 1000003u}) {
        Wave full(2*block+gap);
        for (size_t i=0;i<full.size();++i)
            full[i]=.8*std::sin(.43+2*pi*uint32_t(i*step)/4294967296.);
        Wave left(full.begin(),full.begin()+block),right(full.end()-block,full.end());
        FilterDelay reference,stream;
        ac_coupling(full,50000000,reference);
        ac_coupling(left,50000000,stream);
        ac_coupling(right,50000000,stream,step,gap);
        double error=0;
        for(size_t i=0;i<block;++i) error=std::max(error,std::abs(right[i]-full[block+gap+i]));
        std::cout << "AC gap " << gap << " max sample error " << error << " FS\n";
        check(error<1e-6,"AC transient across disjoint sine records");
    }
}

int main(int argc,char **argv)
{
    try {
        bx71::Engine engine(BX71_HW_MODE_SIM);
        check(engine.is_open(), "open SIM");
        active_hw=engine.hw();
        if (argc==3 && std::string(argv[1])=="--export-replay") { export_replay(active_hw,argv[2]); return 0; }
        test_routes(active_hw);
        test_phase_reference();
        test_welch_replay(active_hw);
        test_rf_progress(engine);
        test_fft_grid();
        test_ac_gap();
        return 0;
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
