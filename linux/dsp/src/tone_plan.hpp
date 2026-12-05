#pragma once

#include "rf_bands.hpp"
#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <vector>

namespace bx71 {

// 一个频段只生成一次实际测量频率表。end[i] 之前的最后一项才是第 i 个显示点。
// 对八点延迟回路，频率步长不超过 Fs/32，才能在稀疏显示网格上正确跟踪相位。
struct TonePlan {
    std::vector<double> hz;
    std::vector<size_t> end;
    std::vector<bx71_tone_result_t> batch;
    size_t next=0, offset=0;

    TonePlan(const RfBand &band,double start,double stop,int points,size_t index,size_t bands,bool delayed)
        : end(points)
    {
        double previous=band.start;
        for(int i=0;i<points;i++) {
            const auto owner=std::min(size_t(i)*bands/(points-1),bands-1);
            if (owner!=index) continue;
            const double f=i==points-1 ? stop : start*std::pow(stop/start,double(i)/(points-1));
            const int steps=delayed ? std::max(1,int(std::ceil((f-previous)*32./band.rate))) : 1;
            for(int k=1;k<=steps;k++) hz.push_back(k==steps ? f : previous+(f-previous)*k/steps);
            end[i]=hz.size();
            previous=f;
        }
    }

    // 一次只预取本频段的短任务。长记录逐点返回，保留原有进度、取消和重试语义。
    const bx71_tone_result_t &take(bx71_hw_t *hw,const bx71_sequence_t &seq,const bx71_tone_windows_t &cuts)
    {
        if(next>=hz.size() || seq.frequency_hz!=hz[next]) throw std::logic_error("Tone plan cursor mismatch");
        if(offset==batch.size()) {
            const uint64_t ticks=uint64_t(seq.count)*seq.divisor+seq.settle_ticks+128;
            const size_t limit=std::clamp<uint64_t>(BX71_RF_SAMPLE_RATE_HZ/4/ticks,1,32);
            batch.resize(std::min(limit,hz.size()-next));
            if(bx71_hw_tone_plan(hw,&seq,hz.data()+next,batch.size(),&cuts,batch.data()))
                throw std::runtime_error(bx71_hw_last_error(hw));
            offset=0;
        }
        ++next;
        return batch[offset++];
    }
};
}
