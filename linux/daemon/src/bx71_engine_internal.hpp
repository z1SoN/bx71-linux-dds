#pragma once

#include "bx71_engine.hpp"
#include "fw.hpp"
#include "../../dsp/src/bench_spectrum.hpp"

#include <complex>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace bx71 {

namespace detail {

uint64_t now_ms();
uint64_t now_us();

std::string format_error(const std::string &msg);
std::string encode_pcm(const void *raw, size_t nbytes);
int channel_index(const J &req);

bool is_async_rf_worker();
void set_async_rf_worker(bool active);

// 移入本帧已校准的 FS 样本，仅读取历史。返回的新状态由示波调用方在两路均成功后一起提交。
BenchChannel append_bench_spectrum(J &reply, bx71_hw_t *hw, Wave samples, double rate, const J &req,
                                   std::unique_ptr<BenchWindow> &cache, const BenchChannel &history,
                                   uint64_t source_epoch);

} // namespace detail
} // namespace bx71
