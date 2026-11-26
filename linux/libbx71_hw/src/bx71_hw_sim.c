#include "bx71_hw_internal.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

typedef struct {
    uint32_t hdmi_test_pattern;
    uint32_t phase_acc; /* 32-bit 连续相位累加器，物理行为与 Xilinx DDS Compiler 完全一致 */
} sim_state_t;

static void sim_close(bx71_hw_t *hw)
{
    free(hw->impl);
    hw->impl = NULL;
}

static int sim_get_caps(bx71_hw_t *hw, bx71_hw_caps_t *out)
{
    sim_state_t *st = (sim_state_t *)hw->impl;
    out->magic             = BX71_PL_MAGIC;
    out->pl_version        = 0x00020100u;
    out->caps_flags        = BX71_CAP_SWEEP_PRODUCT | BX71_CAP_XFFT_F32 |
                             BX71_CAP_HDMI_VDMA | BX71_CAP_DDS_LOOPBACK | BX71_CAP_SIMULATED;
    out->max_sweep_rows    = BX71_HW_MAX_SWEEP_ROWS;
    out->min_xfft_points   = BX71_HW_MIN_XFFT_POINTS;
    out->max_xfft_points   = BX71_HW_MAX_XFFT_POINTS;
    out->hdmi_locked       = 1u;
    out->hdmi_test_pattern = st ? st->hdmi_test_pattern : 0u;
    return 0;
}

static int sim_sweep_product(bx71_hw_t *hw, const double *input, double *output, uint32_t count)
{
    (void)hw;
    for (uint32_t i = 0; i < count; ++i) {
        const double yr = input[4u * i + 0u];
        const double yi = input[4u * i + 1u];
        const double ir = input[4u * i + 2u];
        const double ii = input[4u * i + 3u];
        output[2u * i + 0u] = yr * ir - yi * ii;
        output[2u * i + 1u] = yr * ii + yi * ir;
    }
    return 0;
}

static int sim_fft_f32(bx71_hw_t *hw, const float *in_re_im, float *out_re_im, uint32_t n, int inverse)
{
    (void)hw;
    if (out_re_im != in_re_im)
        memcpy(out_re_im, in_re_im, (size_t)n * 2u * sizeof(float));

    for (uint32_t i = 1, j = 0; i < n; ++i) {
        uint32_t bit = n >> 1;
        while (j & bit) {
            j ^= bit;
            bit >>= 1;
        }
        j ^= bit;
        if (i < j) {
            float tr = out_re_im[2u * i];
            float ti = out_re_im[2u * i + 1u];
            out_re_im[2u * i]      = out_re_im[2u * j];
            out_re_im[2u * i + 1u] = out_re_im[2u * j + 1u];
            out_re_im[2u * j]      = tr;
            out_re_im[2u * j + 1u] = ti;
        }
    }

    const double sign = inverse ? 2.0 * M_PI : -2.0 * M_PI;
    for (uint32_t len = 2; len <= n; len <<= 1) {
        const double ang = sign / (double)len;
        const uint32_t half = len >> 1;
        for (uint32_t i = 0; i < n; i += len) {
            for (uint32_t k = 0; k < half; ++k) {
                const double theta = ang * (double)k;
                const float wr = (float)cos(theta);
                const float wi = (float)sin(theta);
                const uint32_t u = 2u * (i + k);
                const uint32_t v = 2u * (i + k + half);
                const float ar = out_re_im[u];
                const float ai = out_re_im[u + 1u];
                const float br = out_re_im[v] * wr - out_re_im[v + 1u] * wi;
                const float bi = out_re_im[v] * wi + out_re_im[v + 1u] * wr;
                out_re_im[u]      = ar + br;
                out_re_im[u + 1u] = ai + bi;
                out_re_im[v]      = ar - br;
                out_re_im[v + 1u] = ai - bi;
            }
        }
    }

    if (inverse) {
        const float inv_n = 1.0f / (float)n;
        for (uint32_t i = 0; i < 2u * n; ++i)
            out_re_im[i] *= inv_n;
    }
    return 0;
}

static int sim_hdmi_set_test_pattern(bx71_hw_t *hw, int enable)
{
    sim_state_t *st = (sim_state_t *)hw->impl;
    if (st) st->hdmi_test_pattern = enable ? 1u : 0u;
    return 0;
}

static int sim_dds_apply(bx71_hw_t *hw, const bx71_dds_state_t *state)
{
    (void)hw;
    (void)state;
    return 0;
}

/* 逐位复现 dds_wave_capture.v 的 32 位相位累加、4 波形派生与 Q1.15 幅度截断 */
static int sim_dds_capture_i16(bx71_hw_t *hw, int16_t *out_samples, uint32_t count)
{
    sim_state_t *st = (sim_state_t *)hw->impl;
    const bx71_dds_state_t *cfg = &hw->dds_state;
    const uint32_t step = (uint32_t)((uint64_t)cfg->pinc * (uint64_t)cfg->sample_div);
    uint32_t phase = st->phase_acc;

    for (uint32_t i = 0; i < count; ++i) {
        int32_t raw = 0;
        switch (cfg->wave_type) {
            case BX71_WAVE_SINE: {
                double rad = ((double)phase / 4294967296.0) * 2.0 * M_PI;
                raw = (int32_t)llround(sin(rad) * 32767.0);
                break;
            }
            case BX71_WAVE_SQUARE:
                raw = (phase & 0x80000000u) ? -32767 : 32767;
                break;
            case BX71_WAVE_TRIANGLE: {
                uint16_t u = (uint16_t)((phase >> 15) & 0xFFFFu);
                if (phase & 0x80000000u) u = (uint16_t)(~u);
                raw = (int16_t)(u ^ 0x8000u);
                break;
            }
            case BX71_WAVE_SAWTOOTH:
            default: {
                uint16_t u = (uint16_t)(phase >> 16);
                raw = (int16_t)(u ^ 0x8000u);
                break;
            }
        }
        int64_t scaled = ((int64_t)raw * (int64_t)cfg->gain_q15) >> 15;
        if (scaled > 32767) scaled = 32767;
        if (scaled < -32768) scaled = -32768;
        out_samples[i] = (int16_t)scaled;
        phase += step;
    }
    /* 让连续抓取之间保持自然相位推进（模拟示波器自由运行捕获） */
    st->phase_acc = phase + step * 37u;
    return 0;
}

static const bx71_hw_ops_t k_sim_ops = {
    sim_close,
    sim_get_caps,
    sim_sweep_product,
    sim_fft_f32,
    sim_hdmi_set_test_pattern,
    sim_dds_apply,
    sim_dds_capture_i16
};

int bx71_hw_sim_init(bx71_hw_t *hw)
{
    sim_state_t *st = (sim_state_t *)calloc(1, sizeof(sim_state_t));
    if (!st) return -1;
    st->hdmi_test_pattern = 1u;
    st->phase_acc = 0u;
    hw->ops  = &k_sim_ops;
    hw->impl = st;
    return 0;
}
