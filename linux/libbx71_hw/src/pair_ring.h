#pragma once
#include <stdint.h>

enum {
    RING_PA=0x1e800000, BD_BYTES=64, BLOCK_SAMPLES=256,
    PAIR_SLOTS=8192, PAIR_STRIDE=2112, PAIR_BYTES=2064,
    RING_SIZE=PAIR_SLOTS*(BD_BYTES+PAIR_STRIDE),
    RX_CUR = 0x38, RX_TAIL = 0x40, CYCLIC = 0x10
};

// RX_CUR 可以提前指向尚未写入的描述符。回卷后该槽仍有上一圈合法的首尾标记。
// 在 DMA 游标附近找编号最大的完整块，不能在遇到第一对相同的标记时停下。
static inline uint64_t pair_ring_end(const volatile uint32_t *blocks, unsigned cur, uint64_t produced)
{
    for(unsigned back=0;back<16;++back) {
        unsigned slot=(cur-back)&(PAIR_SLOTS-1);
        const volatile uint32_t *p=blocks+slot*(PAIR_STRIDE/4);
        uint32_t lo=p[514],hi=p[515];
        uint64_t stamp=((uint64_t)hi<<32)|lo;
        if(!stamp || ((stamp-1)&255) || (((stamp-1)>>8)&(PAIR_SLOTS-1))!=slot ||
           p[0]!=lo || p[1]!=hi) continue;
        const uint64_t end = stamp - 1 + BLOCK_SAMPLES;
        if (end > produced) produced = end;
    }
    return produced;
}
