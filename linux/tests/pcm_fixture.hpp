#pragma once
#include "remix_transfer.hpp"

// AP 参考数据集按两个 16 位有符号数打包。只在测试输入边界无损扩展到交错 Q31。
inline std::vector<int32_t> fixture_q31(const std::vector<uint32_t> &pcm)
{
    std::vector<int32_t> data;
    data.reserve(pcm.size()*2);
    for (auto pair : pcm) {
        for (int shift : {0,16}) {
            const int sample = int((pair >> shift) & 65535u);
            data.push_back((sample >= 32768 ? sample - 65536 : sample)*65536);
        }
    }
    return data;
}
