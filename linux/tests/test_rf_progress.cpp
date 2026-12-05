#include "bx71_engine.hpp"
#include "nlohmann/json.hpp"
#include "../libbx71_hw/src/bx71_hw_internal.h"
#include <chrono>
#include <condition_variable>
#include <iostream>
#include <stdexcept>
#include <thread>

namespace {
using J = nlohmann::json;
using namespace std::chrono_literals;
void require(bool pass, const char *msg) { if (!pass) throw std::runtime_error(msg); }

// Stop the SIM worker *inside* the first two HAL calls. Data is produced by
// the unchanged SIM implementation only after the test explicitly releases it.
struct {
    std::mutex mutex;
    std::condition_variable changed;
    const bx71_hw_ops_t *original = nullptr;
    bx71_hw_ops_t wrapped{};
    unsigned entered=0, released=0;
    uint32_t samples=0, divisor=0;
} gate;

void paused(unsigned sequence) {
    std::unique_lock<std::mutex> lock(gate.mutex);
    require(gate.changed.wait_for(lock,5s,[&]{return gate.entered==sequence;}),"HAL did not reach expected capture");
}
void release(unsigned through) {
    std::lock_guard<std::mutex> lock(gate.mutex);
    gate.released=through;
    gate.changed.notify_all();
}
}

void test_rf_progress(bx71::Engine &engine) {
    engine.execute("dds_enable\n{\"Enabled\":true}");
    require(J::parse(engine.hid_io("io_capture",R"({"Samples":256})")).at("SampleCount")==256, "HID read while panel owns DDS");
    require(engine.hid_dds_gate(false,true) && bx71_hw_dds_is_enabled(engine.hw())==1,
            "read-only HID disconnect stopped panel");
    require(engine.hid_dds_gate(false) && engine.hid_dds_gate(true), "HID gate control");
    require(engine.hid_dds_gate(false,true) && bx71_hw_dds_is_enabled(engine.hw())==0,
            "HID disconnect left owned DDS enabled");
    auto rpc=[&](const char *op,const J &req) {return J::parse(engine.execute(std::string(op)+"\n"+req.dump()));};
    gate.original=engine.hw()->ops;
    gate.wrapped=*gate.original;
    gate.wrapped.sequence=[](bx71_hw_t *hw,const bx71_sequence_t *s,int32_t *xy,bx71_integrals_t *m) {
        {
            std::unique_lock<std::mutex> lock(gate.mutex);
            unsigned sequence=++gate.entered;
            gate.samples=s->count;gate.divisor=s->divisor;
            gate.changed.notify_all();
            if(sequence<=2 && !gate.changed.wait_for(lock,5s,[&]{return gate.released>=sequence;})) return -1;
        }
        return gate.original->sequence(hw,s,xy,m);
    };
    engine.hw()->ops=&gate.wrapped;
    J prior=nullptr;
    for (const std::string mode:{"log","stepped","transfer","cancel"}) {
        {
            std::lock_guard<std::mutex> lock(gate.mutex);
            gate.entered=gate.released=0;
        }
        bool cancel=mode=="cancel";
        J request={{"Mode",cancel ? "stepped" : mode},{"StartHz",.1},
                   {"StopHz",25e6},{"Points",81},{"Dut","delay8"}};
        J before_io=rpc("io_status",J::object());
        if(cancel)request["Routing"]={{"Matrix",true}};
        J start=rpc("rf_begin",request);
        J job={{"JobId",start.at("JobId")}}, query=job;
        query["SincePoint"]=0;
        paused(1);
        if (!prior.is_null())
            require(engine.execute("rf_poll\n"+prior.dump()).find("Unknown measurement job")!=std::string::npos,"stale job was accepted");
        prior=job;
        J before=rpc("rf_poll",query);
        const J &p=before.at("Progress");
        require(before["State"]=="running" && p["Phase"]=="capture" && p["CompletedPoints"]==0 &&
                before["NextPoint"]==0 && before["Points"].empty(),"unacquired data published");
        require(p["TotalPoints"]>0 && p["BandStartHz"]==.1,"first band/total missing");
        require(p["RecordSamples"]==gate.samples &&
                p["SampleRateHz"]==100000000.0/gate.divisor,"stage differs from actual HAL command");
        const double seconds=gate.samples/(100000000.0/gate.divisor);
        require(p["RecordSeconds"]==seconds,"wrong physical record duration");
        double expected=mode=="transfer" ? 320.0 : mode=="log" ? 188.125 : 80.0;
        require(std::abs(seconds-expected)<1e-6,"unexpected physical acquisition duration");
        if (mode=="stepped") require(std::abs(p["FrequencyHz"].get<double>()-.1)<1e-8,"missing tone frequency");
        std::this_thread::sleep_for(3ms);
        require(rpc("rf_poll",query)["Progress"]["StageElapsedSeconds"]>p["StageElapsedSeconds"],
                "stage clock did not advance while HAL was blocked");
        if (cancel) {
            rpc("rf_cancel",job);
            release(1000);
        } else {
            release(1);
            paused(2);
        }
        J partial=J::array();
        if (!cancel) {
            auto snapshot=rpc("rf_poll",query);
            partial=snapshot["Points"];
            require(snapshot["State"]=="running" && snapshot["Progress"]["Phase"]=="capture" &&
                    !partial.empty() && snapshot["NextPoint"]==partial.size() &&
                    snapshot["Progress"]["CompletedPoints"]==partial.size(),"first real rows missing at next capture");
            query["SincePoint"]=partial.size();
            auto repeated=rpc("rf_poll",query);
            require(repeated["Points"].empty() && repeated["NextPoint"]==partial.size(),"duplicate delta on retry");
            auto replay=rpc("rf_poll",job);
            require(replay["Points"]==partial,"cursor-zero replay differs");
            release(1000);
        }
        J final;
        auto deadline=std::chrono::steady_clock::now()+10s;
        do {
            final=rpc("rf_poll",query);
            for (const auto &row:final.at("Points")) partial.push_back(row);
            query["SincePoint"]=partial.size();
            if (final["State"]!="running") break;
            std::this_thread::sleep_for(1ms);
        } while (std::chrono::steady_clock::now()<deadline);
        if (cancel) {
            require(final["State"]=="cancelled" && final["Progress"]["Phase"]=="cancelled" &&
                    partial.empty(),"cancelled record published data or incorrect final state");
        } else {
            require(final["State"]=="done" && final["Progress"]["Phase"]=="done" &&
                    final["Progress"]["TotalPoints"]==partial.size() &&
                    partial==final.at("Result").at("Points"),"incremental rows differ from exact final result");
            auto terminal=rpc("rf_poll",job);
            require(terminal.at("Result")==final.at("Result") && !terminal.contains("Points"),"terminal reply changed");
        }
        require(rpc("io_status",J::object())==before_io,"monitor pair changed after measurement");
        std::cout<<"progress "<<mode<<" first capture "<<seconds<<" s, published "<<partial.size()<<" rows\n";
    }
    // 每个输出采一次，两个输入共享同一参考。数实际 HAL 调用，避免只看回包漏掉重复工作。
    static unsigned captures;
    auto &forward=engine.hw()->preview_calls[0];
    auto &inverse=engine.hw()->preview_calls[1];
    captures=forward=inverse=0;
    gate.wrapped.sequence=[](bx71_hw_t *hw,const bx71_sequence_t *s,int32_t *xy,bx71_integrals_t *m) {
        ++captures;
        return gate.original->sequence(hw,s,xy,m);
    };
    J matrix={{"Mode","transfer"},{"Precision","Preview"},{"Dut","matrix"},{"StartHz",1e6},{"StopHz",25e6},
              {"Points",17},{"WelchFrames",7},{"Routing",{{"Matrix",true}}}};
    const auto display=rpc("rf_measure",matrix);
    require(captures==2 && forward==2*7*3 && inverse==4 && display.at("Traces").size()==4,
            "reference FFT or physical capture repeated");
    matrix["IncludeRawEstimator"]=true;
    captures=forward=inverse=0;
    const auto detailed=rpc("rf_measure",matrix);
    require(captures==2 && forward==42 && inverse==4, "raw export repeated HAL work");
    for (size_t i=0;i<4;++i) {
        const auto &trace=detailed.at("Traces").at(i);
        const auto &plain=display.at("Traces").at(i);
        const auto &raw=trace.at("Bands").at(0).at("RawEstimator");
        require(raw.at("BinCount")==2049 && raw.at("Frames")==7 && !plain.at("Bands").at(0).contains("RawEstimator")
                && trace.at("Points")==plain.at("Points"), "raw export changed display data");
    }
    matrix["Precision"]="Precise";
    captures=forward=inverse=0;
    const auto exact=rpc("rf_measure",matrix);
    require(captures==2 && forward==0 && inverse==0 && exact.at("SpectrumBackend")=="CPU-FP64",
            "precision mode invoked FP32 or duplicated acquisition");
    matrix.erase("IncludeRawEstimator");
    matrix["Mode"]="log";
    captures=0;
    const auto sweep=rpc("rf_measure",matrix);
    require(captures==2 && sweep.at("Traces").size()==4, "log sweep repeated a capture");
    J step={{"Mode","stepped"},{"Dut","delay8"},{"PhaseEstimator","Worksheet"},
            {"StartHz",1e6},{"StopHz",2e6},{"Points",2},{"Routing",{{"Reference",1},{"Response",2}}}};
    const auto normal=rpc("rf_measure",step);
    step["Routing"]={{"Reference",2},{"Response",1}};
    const auto reversed=rpc("rf_measure",step);
    double degrees=normal.at("Points").at(0).at("PhaseDeg");
    require(std::abs(degrees+28.8)<.001 &&
            std::abs(degrees+reversed.at("Points").at(0).at("PhaseDeg").get<double>())<1e-9,
            "worksheet reference direction");
    step["Routing"]={{"Matrix",true}};
    require(engine.execute("rf_measure\n"+step.dump()).find("!BX71ERROR")==0,
            "generator presented as a captured reference");

    // Deliberately perturb the first acquisition, then deliver a calibrated
    // second harmonic. Use the real sequence path, not precomputed result JSON.
    auto saved=rpc("io_status",J::object());
    static unsigned records;
    records=0;
    gate.wrapped.sequence=[](bx71_hw_t *hw,const bx71_sequence_t *s,int32_t *xy,bx71_integrals_t *m) {
        if(gate.original->sequence(hw,s,xy,m))return -1;
        ++records;
        if(!(s->mode & BX71_SEQ_ROUTED) || hw->io.out[0].enabled || hw->io.out[1].enabled)return -1;
        double theta=std::atan2(m->first_i,m->first_q);
        m->i[1]=m->q[1]=m->sum[1]=m->power[1]=0;
        for(unsigned j=0;j<s->count;j++){
            const double angle=theta+6.283185307179586*s->frequency_hz*s->divisor*j/1e8;
            const double u=s->gain*std::sin(angle),v=s->gain*std::cos(angle);
            double y=u+.01*s->gain*std::sin(2*angle);
            if(records==1 && j<s->count/3)y*=.25;
            xy[2*j+1]=int32_t(std::llround(y*2147483648.));
            m->i[1]+=u*y;m->q[1]+=v*y;m->sum[1]+=y;m->power[1]+=y*y;
        }
        return 0;
    };
    auto real=rpc("rf_measure",{{"Mode","stepped"},{"Dut","direct"},{"StartHz",1562500.},{"StopHz",3125000.},
        {"Points",2},{"SettlingAlgorithm","flat"},{"SettlingPoints",3},{"TolerancePercent",1.},{"Harmonics",5},
        {"Routing",{{"Output",2},{"Reference",0},{"Response",2}}}});
    auto &first=real["Points"][0];
    require(records==3 && first["Attempts"]==2 && first["Settled"]==true,"failed to retry drifting input");
    require(std::abs(first["Harmonics"][0]["Dbc"].get<double>()+40)<.001 &&
            std::abs(first["THDPercent"].get<double>()-1)<.0001,"incorrect harmonic measurement");
    // 同时请求两个响应。第一次只有第二路漂移，重试必须覆盖整对，不能给第一路
    // 单独发布旧结果，也不能为了第二条曲线再采一次。
    records=0;
    auto both=rpc("rf_measure",{{"Mode","stepped"},{"Dut","direct"},{"StartHz",1562500.},{"StopHz",3125000.},
        {"Points",2},{"SettlingAlgorithm","flat"},{"SettlingPoints",3},{"TolerancePercent",1.},{"Harmonics",5},
        {"Routing",{{"Output",2},{"Reference",0},{"Response",0}}}});
    const auto &traces=both.at("Traces");
    require(records==3 && both.at("CaptureSamples")==3*4096 && traces.size()==2,
            "paired step repeated a capture");
    require(traces[0].at("Path")=="H12" && traces[1].at("Path")=="H22" &&
            traces[0].at("Points")[0].at("Attempts")==2 && traces[1].at("Points")==real.at("Points"),
            "paired step lost a retry or changed the second response");
    gate.wrapped.sequence=[](bx71_hw_t*,const bx71_sequence_t*,int32_t*,bx71_integrals_t*){return -1;};
    require(engine.execute("rf_measure\n{\"Mode\":\"log\",\"Routing\":{\"Matrix\":true}}").find("!BX71ERROR")==0,
            "failed record reported as success");
    require(saved==rpc("io_status",J::object()),"error did not restore output settings");
    std::cout<<"settling retry, H2 -40 dBc / THD 1%, failure restore passed\n";
    engine.hw()->ops=gate.original;
}
