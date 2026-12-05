#pragma once
#include "fw.hpp"
#include "bx71_hw.h"
#include <cstdint>
#include <cmath>
#include <stdexcept>
#include <algorithm>
namespace bx71 {
inline int32_t q31(double v) {
    return int32_t(std::llround(std::clamp(v*2147483648.,-2147483648.,2147483647.)));
}
// 32 位整数能精确转成 double。除以 2^31 只改变指数，全程保留最低位。
inline double from_q31(int32_t v) { return v / 2147483648.; }
struct PairRecord {
    std::vector<int32_t> raw;
    bx71_integrals_t stats{};
    explicit PairRecord(size_t n):raw(2*n) {}
    void acquire(bx71_hw_t *hw,const bx71_sequence_t &seq) {
        if(raw.size()!=2*seq.count) throw std::logic_error("Wrong paired buffer length");
        checkpoint();
        if(bx71_hw_sequence(hw,&seq,raw.data(),&stats))
            throw std::runtime_error(bx71_hw_last_error(hw));
        checkpoint();
    }
    double get(size_t n,int ch) const {return from_q31(raw[2*n+ch]);}
    J timing() const {
        return {{"FirstTick",stats.first_tick},{"LastTick",stats.last_tick},
                {"TimebaseHz",BX71_RF_SAMPLE_RATE_HZ},{"PairedQ31",true}};
    }
};

// 一列只激励一路输出。数据只属于本频段，两路分析直接读取同一份采集，禁止跨频段回放。
struct RfPairPass {
    int output, reference, response;
    RfPairPass(int output, int reference, int response)
        : output(output), reference(reference), response(response) {}

    void select_output(bx71_sequence_t &seq) const {
        seq.mode |= BX71_SEQ_ROUTED;
        if (output == 2) seq.mode |= BX71_SEQ_OUT2;
    }
    void capture(PairRecord &record, bx71_hw_t *hw, bx71_sequence_t seq) const {
        select_output(seq);
        record.acquire(hw, seq);
    }
};

// 每次只保留当前频段。单响应不分配第二路。原始输入保持不变，观察器可直接导出。
struct BandSignals {
    Wave reference, primary, secondary;
    explicit BandSignals(size_t size, bool both = false)
        : reference(size), primary(size), secondary(both ? size : 0) {}

    void decode(const PairRecord &record, const RfPairPass *route, const int32_t *drive) {
        if (record.raw.size() != 2 * reference.size()) throw std::logic_error("Wrong band length");
        const int ref = route ? route->reference : 1;
        const int out = route ? route->response : 2;
        uint32_t prbs = 1;
        for (size_t i = 0; i < reference.size(); ++i) {
            if (ref) reference[i] = record.get(i, ref - 1);
            else if (drive) reference[i] = from_q31(drive[i]);
            else {
                // 与硬件同一初态，按有效样本对推进一次，不受 DMA 停顿影响。
                reference[i] = (prbs & 1u) ? .5 : -.5;
                prbs = (prbs >> 1) ^ ((prbs & 1u) ? 0x80200003u : 0);
            }
            primary[i] = record.get(i, out - 1);
            if (!secondary.empty()) secondary[i] = record.get(i, 1);
        }
    }
};
inline uint32_t wait_ticks(bx71_hw_t *hw,const J &req) {
    bx71_io_t io{};
    bx71_hw_io_get(hw,&io);
    const double ms=req.value("SettlingMs",io.external ? 50. : 0.);
    if(!(ms>=0 && ms<=10000)) throw std::invalid_argument("SettlingMs must be 0..10000");
    return uint32_t(std::llround(ms * (BX71_RF_SAMPLE_RATE_HZ / 1000.0)));
}
}
