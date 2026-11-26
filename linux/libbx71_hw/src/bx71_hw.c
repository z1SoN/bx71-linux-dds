#include "bx71_hw_internal.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

void bx71_hw_set_error(bx71_hw_t *hw, const char *fmt, ...)
{
    if (!hw) return;
    va_list args;
    va_start(args, fmt);
    vsnprintf(hw->error, sizeof(hw->error), fmt, args);
    va_end(args);
}

static int is_valid_xfft_n(uint32_t n)
{
    return n >= BX71_HW_MIN_XFFT_POINTS && n <= BX71_HW_MAX_XFFT_POINTS && ((n & (n - 1u)) == 0u);
}

static void init_default_dds_state(bx71_hw_t *hw)
{
    /* 默认物理配置：100 kHz 正弦波、0.8 FS 幅度、50 MSPS 内部数字回环 */
    hw->dds_state.wave_type      = BX71_WAVE_SINE;
    hw->dds_state.pinc           = (uint32_t)llround((100000.0 / BX71_HW_DDS_CLOCK_HZ) * 4294967296.0);
    hw->dds_state.sample_div     = 1u;
    hw->dds_state.sample_rate_hz = 50000000u;
    hw->dds_state.gain_q15       = 26214u;
    hw->dds_state.loopback_sel   = 0u;
    hw->dds_state.actual_freq_hz = (double)hw->dds_state.pinc * BX71_HW_DDS_CLOCK_HZ / 4294967296.0;
}

bx71_hw_t *bx71_hw_open(bx71_hw_mode_t mode)
{
    bx71_hw_t *hw = (bx71_hw_t *)calloc(1, sizeof(bx71_hw_t));
    if (!hw) return NULL;
    init_default_dds_state(hw);

    if (mode == BX71_HW_MODE_HARDWARE) {
        if (bx71_hw_linux_init(hw) == 0)
            return hw;
        free(hw);
        return NULL;
    }

    if (mode == BX71_HW_MODE_AUTO) {
        if (bx71_hw_linux_init(hw) == 0)
            return hw;
        hw->error[0] = '\0';
    }

    if (bx71_hw_sim_init(hw) != 0) {
        free(hw);
        return NULL;
    }
    return hw;
}

void bx71_hw_close(bx71_hw_t *hw)
{
    if (!hw) return;
    if (hw->ops && hw->ops->close)
        hw->ops->close(hw);
    free(hw);
}

int bx71_hw_get_caps(bx71_hw_t *hw, bx71_hw_caps_t *out)
{
    if (!hw || !out || !hw->ops || !hw->ops->get_caps)
        return -1;
    return hw->ops->get_caps(hw, out);
}

int bx71_hw_sweep_product(bx71_hw_t *hw, const double *input, double *output, uint32_t count)
{
    if (!hw || !input || !output || count == 0 || !hw->ops || !hw->ops->sweep_product) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_sweep_product");
        return -1;
    }
    uint32_t offset = 0;
    while (offset < count) {
        uint32_t batch = count - offset;
        if (batch > BX71_HW_MAX_SWEEP_ROWS)
            batch = BX71_HW_MAX_SWEEP_ROWS;
        int rc = hw->ops->sweep_product(hw, input + (size_t)offset * 4u, output + (size_t)offset * 2u, batch);
        if (rc != 0)
            return rc;
        offset += batch;
    }
    return 0;
}

int bx71_hw_fft_f32(bx71_hw_t *hw, const float *in_re_im, float *out_re_im, uint32_t n, int inverse)
{
    if (!hw || !in_re_im || !out_re_im || !is_valid_xfft_n(n) || !hw->ops || !hw->ops->fft_f32) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_fft_f32 (n must be power-of-two in [256, 16384])");
        return -1;
    }
    return hw->ops->fft_f32(hw, in_re_im, out_re_im, n, inverse);
}

int bx71_hw_rta_spectrum_f32(bx71_hw_t *hw, const float *samples, float *mag_dbfs, uint32_t n)
{
    if (!hw || !samples || !mag_dbfs || !is_valid_xfft_n(n)) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_rta_spectrum_f32");
        return -1;
    }

    float *in_buf  = (float *)malloc((size_t)n * 2u * sizeof(float));
    float *out_buf = (float *)malloc((size_t)n * 2u * sizeof(float));
    if (!in_buf || !out_buf) {
        free(in_buf);
        free(out_buf);
        bx71_hw_set_error(hw, "Out of memory in bx71_hw_rta_spectrum_f32");
        return -1;
    }

    const double step = 2.0 * M_PI / (double)n;
    for (uint32_t i = 0; i < n; ++i) {
        float w = (float)(0.5 - 0.5 * cos(step * (double)i));
        in_buf[2u * i]     = samples[i] * w;
        in_buf[2u * i + 1] = 0.0f;
    }

    int rc = bx71_hw_fft_f32(hw, in_buf, out_buf, n, 0);
    free(in_buf);
    if (rc != 0) {
        free(out_buf);
        return rc;
    }

    const uint32_t half = n / 2u;
    const double dc_scale = 2.0 / (double)n;
    const double ac_scale = 4.0 / (double)n;
    for (uint32_t k = 0; k <= half; ++k) {
        double re = (double)out_buf[2u * k];
        double im = (double)out_buf[2u * k + 1u];
        double mag = sqrt(re * re + im * im) * ((k == 0u || k == half) ? dc_scale : ac_scale);
        mag_dbfs[k] = (mag > 1e-9) ? (float)(20.0 * log10(mag)) : -180.0f;
    }

    free(out_buf);
    return 0;
}

int bx71_hw_dds_config(
    bx71_hw_t *hw,
    bx71_wave_type_t wave_type,
    double freq_hz,
    double gain_norm,
    uint32_t sample_rate_hz,
    int loopback_sel,
    bx71_dds_state_t *out_state)
{
    if (!hw || !hw->ops || !hw->ops->dds_apply) {
        bx71_hw_set_error(hw, "DDS backend unavailable");
        return -1;
    }
    if ((uint32_t)wave_type > (uint32_t)BX71_WAVE_SAWTOOTH ||
        !(freq_hz >= 0.1 && freq_hz <= 10000000.0) ||
        !(gain_norm >= 0.0 && gain_norm <= 1.0) ||
        sample_rate_hz < 1000u || sample_rate_hz > 50000000u) {
        bx71_hw_set_error(hw, "Invalid DDS parameters (freq 0.1..10MHz, gain 0..1, fs 1k..50MHz)");
        return -1;
    }

    /* 物理换算：
     *   1) PINC = round(freq_hz / 50MHz * 2^32)，32 位相位步进字，步进精度 0.0116 Hz
     *   2) sample_div = round(50MHz / sample_rate_hz)，控制捕获侧抽取采样率
     *   3) gain_q15 = round(gain_norm * 32767)，控制 Q1.15 数字幅度 */
    bx71_dds_state_t st;
    st.wave_type = (uint32_t)wave_type;
    double raw_pinc = (freq_hz / BX71_HW_DDS_CLOCK_HZ) * 4294967296.0;
    if (raw_pinc < 1.0) raw_pinc = 1.0;
    if (raw_pinc > 2147483647.0) raw_pinc = 2147483647.0;
    st.pinc = (uint32_t)llround(raw_pinc);

    uint32_t div = (uint32_t)llround(BX71_HW_DDS_CLOCK_HZ / (double)sample_rate_hz);
    if (div < 1u) div = 1u;
    st.sample_div     = div;
    st.sample_rate_hz = (uint32_t)llround(BX71_HW_DDS_CLOCK_HZ / (double)div);
    st.gain_q15       = (uint32_t)llround(gain_norm * 32767.0);
    st.loopback_sel   = loopback_sel ? 1u : 0u;
    st.actual_freq_hz = (double)st.pinc * BX71_HW_DDS_CLOCK_HZ / 4294967296.0;

    int rc = hw->ops->dds_apply(hw, &st);
    if (rc != 0) return rc;

    hw->dds_state = st;
    if (out_state) *out_state = st;
    return 0;
}

int bx71_hw_dds_get_state(bx71_hw_t *hw, bx71_dds_state_t *out_state)
{
    if (!hw || !out_state) return -1;
    *out_state = hw->dds_state;
    return 0;
}

int bx71_hw_dds_capture_i16(bx71_hw_t *hw, int16_t *out_samples, uint32_t count)
{
    if (!hw || !out_samples || !hw->ops || !hw->ops->dds_capture_i16 ||
        count < 64u || count > BX71_HW_MAX_CAP_SAMPLES || (count & 1u) != 0u) {
        bx71_hw_set_error(hw, "Invalid capture count (must be even in [64, 16384])");
        return -1;
    }
    return hw->ops->dds_capture_i16(hw, out_samples, count);
}

int bx71_hw_hdmi_set_test_pattern(bx71_hw_t *hw, int enable)
{
    if (!hw || !hw->ops || !hw->ops->hdmi_set_test_pattern)
        return -1;
    return hw->ops->hdmi_set_test_pattern(hw, enable ? 1 : 0);
}

const char *bx71_hw_last_error(const bx71_hw_t *hw)
{
    return hw ? hw->error : "Null handle";
}
