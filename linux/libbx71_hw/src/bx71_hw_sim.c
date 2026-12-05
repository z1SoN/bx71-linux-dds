// 主机后端直接生成同步 Q31 样本。仅模拟采样值和时基，不模拟模拟前端或 DMA。
#include "bx71_hw_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    uint64_t phase[2], position, stream;
    uint64_t rng[2][2];
} sim_state_t;

static void sim_close(bx71_hw_t *hw)
{
    free(hw->impl);
    hw->impl = NULL;
}

static int sim_get_caps(bx71_hw_t *hw, bx71_hw_caps_t *out)
{
    (void)hw;
    out->magic = BX71_PL_MAGIC;
    out->pl_version = BX71_PL_VERSION;
    out->caps_flags = BX71_CAP_FABRIC | BX71_CAP_DUPLEX_Q31 | BX71_CAP_DDS_LOOPBACK |
                      BX71_CAP_RF_LOOPBACK | BX71_CAP_RF_DIVISOR | BX71_CAP_TPDF32 | BX71_CAP_SIMULATED;
    return 0;
}

static int cancelled(bx71_hw_t *hw, uint32_t index)
{
    if (index % 256 || !hw->rf_cancelled || !hw->rf_cancelled(hw->rf_cancel_context)) return 0;
    bx71_hw_set_error(hw, "Measurement cancelled");
    return 1;
}

static int sim_io_set(bx71_hw_t *hw, const bx71_io_t *config, unsigned reset)
{
    sim_state_t *state = hw->impl;
    for (int ch = 0; ch < 2; ++ch) {
        if (reset & (1u << ch)) state->phase[ch] = 0;
    }
    (void)config;
    ++state->stream;
    state->position = 0;
    return 0;
}

/* 统一用 100 MHz 的拍数描述时间。每拍相位前进 hz / 100 MHz 圈，无符号加法自动回绕。 */
static uint64_t phase_step(double hz)
{
    return (uint64_t)llround(ldexp(hz / BX71_RF_SAMPLE_RATE_HZ, 64));
}

// 主机只模拟每个读出样本的量化分布，不模拟 FPGA 的连续时钟和降采样滤波。
static double tpdf(uint64_t rng[2])
{
    uint64_t a=rng[0], b=rng[1];
    a ^= a << 13; a ^= a >> 7; a ^= a << 17;
    b ^= b << 17; b ^= b >> 7; b ^= b << 13;
    rng[0]=a; rng[1]=b;
    return ldexp((double)(a >> 33) - (double)(b >> 33), -31);
}

static int32_t output_code(const bx71_output_t *out, uint64_t phase, uint64_t rng[2])
{
    // 与 FPGA 一致。关闭 GEN 后仍量化零输入，忽略配置中的信号和直流偏置。
    if (out->muted) return 0;
    if (!out->enabled) return out->dither ? (int32_t)floor(tpdf(rng) + .5) : 0;
    double p = ldexp((double)phase, -64) + out->phase_deg / 360.0;
    p -= floor(p);
    double wave;
    switch (out->wave) {
    case BX71_WAVE_SINE:
        wave = sin(2 * M_PI * p);
        break;
    case BX71_WAVE_SQUARE:
        wave = p < 0.5 ? 1.0 : -1.0;
        break;
    case BX71_WAVE_TRIANGLE:
        wave = 1.0 - 4.0 * fabs(p - 0.5);
        break;
    default:
        wave = 2.0 * p - 1.0;
        break;
    }
    double code = (wave * out->gain + out->offset) * 2147483648.0;
    if (out->dither) code = floor(code + tpdf(rng) + .5);
    if (code >= INT32_MAX) return INT32_MAX;
    if (code <= INT32_MIN) return INT32_MIN;
    return (int32_t)llround(code);
}

/* 首点偏移和点间隔均为发生器拍数。只推进相位，流号和监视游标由调用者管理。 */
static void sample_pair(bx71_hw_t *hw, int32_t *xy, uint32_t count, uint64_t start, uint32_t stride)
{
    sim_state_t *state = hw->impl;
    for (int ch = 0; ch < 2; ++ch) {
        const bx71_output_t *out = &hw->io.out[ch];
        const uint64_t step = phase_step(out->hz);
        uint64_t phase = state->phase[ch] + start * step;
        for (uint32_t i = 0; i < count; ++i) {
            xy[2 * i + ch] = output_code(out, phase, state->rng[ch]);
            phase += stride * step;
        }
        state->phase[ch] = phase;
    }
}

static int sim_io_capture(bx71_hw_t *hw, int32_t *xy, unsigned n, bx71_capture_info_t *info)
{
    sim_state_t *state = hw->impl;
    const unsigned ticks_per_pair = BX71_RF_SAMPLE_RATE_HZ / BX71_MONITOR_RATE_HZ;
    sample_pair(hw, xy, n, 0, ticks_per_pair * hw->dds_state.sample_div);
    info->first_sample = state->position;
    info->stream_id = state->stream;
    info->skipped = 0;
    state->position += n;
    info->produced = state->position;
    return 0;
}

static int capture_live(bx71_hw_t *hw, const bx71_sequence_t *seq, int32_t *xy, uint64_t *first)
{
    if (seq->mode & BX71_SEQ_RISING) {
        const unsigned lane = (seq->mode & BX71_SEQ_TRIGGER2) != 0;
        const bx71_output_t *out = &hw->io.out[lane];
        const sim_state_t *state = hw->impl;
        const uint64_t step = phase_step(out->hz);
        uint64_t phase = state->phase[lane] + *first * step;
        uint64_t rng[2]={state->rng[lane][0],state->rng[lane][1]};
        int32_t prior = output_code(out, phase - step, rng);
        /* 硬件观察每拍的符号，命中后才按 divisor 跳点。搜索期间只计算触发路。
         * 维持模拟器原有的百万次搜索上限，超时或取消不改监视流状态。 */
        const uint32_t limit = 1000000;
        uint32_t waited = 0;
        if (!out->muted && out->enabled && out->gain > 0 && fabs(out->offset) <= out->gain) {
            for (; waited < limit; ++waited, phase += step) {
                if (cancelled(hw, waited)) return -1;
                const int32_t current = output_code(out, phase, rng);
                if (prior < 0 && current >= 0) break;
                prior = current;
            }
        } else {
            waited = limit;
        }
        if (waited == limit) {
            bx71_hw_set_error(hw, "Trigger timeout");
            return -1;
        }
        *first += waited;
    }
    sample_pair(hw, xy, seq->count, *first, seq->divisor);
    return 0;
}

/* 有限激励和监视器分开。测试夹具按已经播放的原码产生延迟，前 8 点补零。 */
static void generate_pair(const bx71_sequence_t *seq, uint32_t k, double tone, uint32_t *prbs,
                          int32_t history[8], int32_t *xy)
{
    const unsigned mode = seq->mode;
    const int stereo = (mode & BX71_SEQ_STEREO) != 0;
    int32_t x;
    if (mode & BX71_RF_PRBS) {
        x = (*prbs & 1u) ? 1073741824 : -1073741824;
        *prbs = (*prbs >> 1) ^ ((*prbs & 1u) ? 0x80200003u : 0);
    } else if (mode & BX71_SEQ_TONE) {
        x = (int32_t)llround(2147483647.0 * tone);
    } else {
        x = seq->wave[stereo ? 2 * k : k];
    }

    const int32_t delayed = history[k % 8];
    history[k % 8] = x;
    int32_t y = x;
    if (mode & BX71_SEQ_FIXTURE) {
        const int second = (mode & BX71_SEQ_OUT2) != 0;
        y = second ? (x >> 1) : (delayed >> 3);
        if (second) x = delayed >> 4;
    } else if (stereo) {
        y = seq->wave[2 * k + 1];
    } else if (mode & BX71_RF_DELAY8_HALF) {
        y = delayed >> 1;
    }
    xy[2 * k] = x;
    xy[2 * k + 1] = y;
}

static int sim_sequence(bx71_hw_t *hw, const bx71_sequence_t *seq, int32_t *xy, bx71_integrals_t *m)
{
    sim_state_t *state = hw->impl;
    const int live = (seq->mode & BX71_SEQ_LIVE) != 0;
    /* 与 fabric 的 settle+16 倒计时和下一拍取样对应。时间相对本次启动。 */
    m->first_tick = (uint64_t)seq->settle_ticks + 17;
    if (live && capture_live(hw, seq, xy, &m->first_tick)) return -1;
    m->last_tick = m->first_tick + (uint64_t)(seq->count - 1) * seq->divisor;

    int32_t history[8] = {0};
    uint32_t prbs = 1;
    const uint64_t step = phase_step(seq->frequency_hz);
    /* tone 从同步复位到输出经过 8 拍，首点相位对应 settle+9。 */
    uint64_t phase = step * (seq->settle_ticks + 9u);
    for (uint32_t k = 0; k < seq->count; ++k, phase += step * seq->divisor) {
        if (cancelled(hw, k)) return -1;
        double ri, rq;
        if (live) {
            // 数字回环时，积分器的参考端就是两个当前发生器输出。
            ri = ldexp(xy[2 * k], -31);
            rq = ldexp(xy[2 * k + 1], -31);
        } else {
            const double angle = ldexp((double)phase, -64) * (2 * M_PI);
            ri = seq->gain * sin(angle);
            rq = seq->gain * cos(angle);
            generate_pair(seq, k, ri, &prbs, history, xy);
        }
        if (k == 0) {
            m->first_i = ri;
            m->first_q = rq;
        }
        for (int ch = 0; ch < 2; ++ch) {
            const double value = ldexp(xy[2 * k + ch], -31);
            m->power[ch] += value * value;
            m->sum[ch] += value;
            m->i[ch] += ri * value;
            m->q[ch] += rq * value;
            if (!k || value < m->minimum[ch]) m->minimum[ch] = value;
            if (!k || value > m->maximum[ch]) m->maximum[ch] = value;
        }
    }
    state->position = 0;
    ++state->stream;
    return 0;
}

static const bx71_hw_ops_t k_sim_ops = {
    .close=sim_close, .get_caps=sim_get_caps, .io_set=sim_io_set,
    .io_capture=sim_io_capture, .sequence=sim_sequence
};

int bx71_hw_sim_init(bx71_hw_t *hw)
{
    sim_state_t *st = (sim_state_t *)calloc(1, sizeof(sim_state_t));
    if (!st) return -1;
    st->rng[0][0]=UINT64_C(0xd1b54a32d192ed03); st->rng[0][1]=UINT64_C(0x94d049bb133111eb);
    st->rng[1][0]=UINT64_C(0x9e3779b97f4a7c15); st->rng[1][1]=UINT64_C(0xbf58476d1ce4e5b9);
    hw->ops = &k_sim_ops;
    hw->impl = st;
    return 0;
}
