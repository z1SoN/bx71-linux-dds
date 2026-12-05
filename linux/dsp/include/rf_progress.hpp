#pragma once
#include "rf_bands.hpp"
#include "nlohmann/json.hpp"
#include <functional>

namespace bx71 {
// Optional synchronous notifications, emitted by the worker that actually
// acquires and analyzes the record. None of the handlers may wait for a poll.
struct RfPairPass;
struct TonePlan;
struct RfProgress {
    std::function<void(size_t)> total;
    std::function<void(const char *, const RfBand &, size_t, double)> stage;
    std::function<void(const nlohmann::json &)> point;
    RfPairPass *pass=nullptr;
    TonePlan *tones=nullptr; // 仅当前频段内有效，不交给异步客户端。
    void report(const char *phase, const RfBand &band, size_t samples, double tone = 0) const {
        if (stage) stage(phase, band, samples, tone);
    }
};
}
