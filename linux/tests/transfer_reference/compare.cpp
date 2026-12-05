#include "../pcm_fixture.hpp"
#include "remix_transfer.hpp"
#include <fstream>
#include <iostream>
#include <memory>
#include <string>

// 与测量服务链接同一套引擎对象，复用真实的取消检查和 FFT。
int main(int argc, char **argv) {
    if (argc!=2) return 2;
    try {
        const std::string dir=argv[1];
        std::ifstream pcm(dir+"/xy.bin",std::ios::binary);
        std::vector<uint32_t> xy(16384);
        if (!pcm.read(reinterpret_cast<char*>(xy.data()),xy.size()*4)) throw std::runtime_error("PCM missing");
        auto expected=J::parse(std::ifstream(dir+"/reference.json"));
        std::unique_ptr<bx71_hw_t, decltype(&bx71_hw_close)> hw(bx71_hw_open(BX71_HW_MODE_SIM),bx71_hw_close);
        for (const auto &mode:{"H1","H2","MagnitudeOnly"}) {
            auto got=bx71::remix_transfer_q31(hw.get(),fixture_q31(xy),48000,20,20000,201,mode);
            const auto &ref=expected.at(mode);
            if (got["DelaySamples"]!=ref["Delay"] || got["ValidBandCount"]!=ref["ValidBandCount"])
                throw std::runtime_error("IR delay or bin validity mismatch");
            double dg=0, dp=0, dc=0, ds=0;
            for (const auto &p:got.at("Points")) {
                const int bin=int(std::lround(p.at("FrequencyHz").get<double>()*4096/48000.));
                const auto &q=ref.at("Bins").at(bin-2);
                if (p["FrequencyHz"]!=q["Hz"] || p["PhaseDeg"].is_null()!=q["Phase"].is_null())
                    throw std::runtime_error("Frequency/phase mask mismatch");
                dg=std::max(dg,std::abs(p.at("GainDb").get<double>()-q.at("Gain").get<double>()));
                if (!p.at("PhaseDeg").is_null()) dp=std::max(dp,std::abs(std::remainder(
                    p.at("PhaseDeg").get<double>()-q.at("Phase").get<double>(),360.)));
                dc=std::max(dc,std::abs(p.at("Coherence").get<double>()-q.at("Coherence").get<double>()));
                for (auto pair:{std::pair{"ReferencePsd","RefPsd"},std::pair{"OutputPsd","MeasPsd"}})
                    ds=std::max(ds,std::abs(p.at(pair.first).get<double>()/q.at(pair.second).get<double>()-1));
            }
            std::cout<<mode<<" bins="<<got["Points"].size()<<" gain_dB="<<dg<<" phase_deg="<<dp
                     <<" coherence="<<dc<<" relative_PSD="<<ds<<" delay="<<got["DelaySamples"]<<"\n";
            if (dg>0.0001 || dp>0.001 || dc>0.00001 || ds>0.00001) return 1;
        }
    } catch(const std::exception &e) { std::cerr<<e.what()<<"\n"; return 1; }
}
