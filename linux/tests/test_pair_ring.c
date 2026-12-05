#include "pair_ring.h"
#include <stdio.h>

static uint32_t data[PAIR_SLOTS * (PAIR_STRIDE / 4)];

static void mark(uint64_t block, int complete)
{
    uint64_t stamp = block * BLOCK_SAMPLES + 1;
    uint32_t *p = data + (block % PAIR_SLOTS) * (PAIR_STRIDE / 4);
    p[0] = (uint32_t)stamp;
    p[1] = stamp >> 32;
    if(complete) {
        p[514] = p[0];
        p[515] = p[1];
    }
}

int main(void)
{
    uint64_t end = 0;
    const uint64_t total = 4 * PAIR_SLOTS;
    for(uint64_t i = 0; i < total; ++i) {
        mark(i, 1);
        // 模拟描述符预取。最前面的槽仍有上一圈数据，前一槽可能刚写完包头。
        mark(i+1, 0);
        for(unsigned ahead = 0; ahead <= 5; ++ahead) {
            unsigned cur = (i+ahead) % PAIR_SLOTS;
            uint64_t actual = pair_ring_end(data, cur, end);
            if(actual != (i+1) * BLOCK_SAMPLES) {
                fprintf(stderr, "block=%llu ahead=%u end=%llu\n",
                        (unsigned long long)i, ahead, (unsigned long long)actual);
                return 1;
            }
        }
        end += BLOCK_SAMPLES;
    }
    // DMA 第 32 位进位，低字重用。残缺包、错槽及过期的游标均不能导致进度倒退。
    uint64_t wrap = UINT64_C(1) << 24;
    mark(wrap, 1);
    mark(wrap+1, 0);
    uint32_t *wrong = data + 2 * (PAIR_STRIDE / 4);
    wrong[0] = wrong[514] = 0x101;
    wrong[1] = wrong[515] = 5;
    end = (wrap+1)*BLOCK_SAMPLES;
    if(pair_ring_end(data, 3, 0) != end || pair_ring_end(data, 100, end) != end) return 1;
    puts("Pair ring: 4 laps, cursor lookahead, partial packets and 64-bit stamps passed");
    return 0;
}
