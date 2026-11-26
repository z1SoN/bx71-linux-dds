#ifndef BX71_HW_H
#define BX71_HW_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(_WIN32) && defined(BX71_HW_BUILD_DLL)
#define BX71_HW_API __declspec(dllexport)
#elif defined(_WIN32) && defined(BX71_HW_USE_DLL)
#define BX71_HW_API __declspec(dllimport)
#elif defined(__GNUC__)
#define BX71_HW_API __attribute__((visibility("default")))
#else
#define BX71_HW_API
#endif

#define BX71_PL_MAGIC            0x42583732u /* "BX72" */
#define BX71_HW_MAX_SWEEP_ROWS   32768u
#define BX71_HW_MIN_XFFT_POINTS  256u
#define BX71_HW_MAX_XFFT_POINTS  16384u
#define BX71_HW_DDS_CLOCK_HZ     50000000.0  /* 50 MHz PS FCLK_CLK1 精密采样主时钟 */
#define BX71_HW_MAX_CAP_SAMPLES  16384u

/* PL 能力位掩码（与 bx71_pl_ctrl 0x08 CAPABILITIES 寄存器逐位对应） */
#define BX71_CAP_SWEEP_PRODUCT   (1u << 0)
#define BX71_CAP_XFFT_F32        (1u << 1)
#define BX71_CAP_HDMI_VDMA       (1u << 2)
#define BX71_CAP_DDS_LOOPBACK    (1u << 3)
#define BX71_CAP_SIMULATED       (1u << 31)

typedef enum {
    BX71_HW_MODE_AUTO     = 0, /* 优先连接 Zynq Linux UIO/DMA 真实硬件，不可用则自动降级仿真 */
    BX71_HW_MODE_HARDWARE = 1, /* 强制真实 Zynq PL 硬件，失败返回 NULL */
    BX71_HW_MODE_SIM      = 2  /* 强制软件物理参考仿真器 */
} bx71_hw_mode_t;

typedef enum {
    BX71_WAVE_SINE     = 0, /* 官方 Xilinx DDS Compiler 查表正弦波 */
    BX71_WAVE_SQUARE   = 1, /* 相位最高位派生方波 */
    BX71_WAVE_TRIANGLE = 2, /* 相位折叠对称三角波 */
    BX71_WAVE_SAWTOOTH = 3  /* 相位高 16 位线性锯齿波 */
} bx71_wave_type_t;

typedef struct {
    uint32_t magic;
    uint32_t pl_version;
    uint32_t caps_flags;
    uint32_t max_sweep_rows;
    uint32_t min_xfft_points;
    uint32_t max_xfft_points;
    uint32_t hdmi_locked;
    uint32_t hdmi_test_pattern;
} bx71_hw_caps_t;

typedef struct {
    uint32_t wave_type;         /* bx71_wave_type_t */
    uint32_t pinc;              /* 实际写入官方 DDS 的 32 位相位步进字 */
    uint32_t sample_div;        /* 采样抽取分频比 (>=1) */
    uint32_t sample_rate_hz;    /* 有效捕获采样率 = 50,000,000 / sample_div */
    uint32_t gain_q15;          /* 实际写入的 Q1.15 幅度 (0..32767) */
    uint32_t loopback_sel;      /* 0=内部数字回环, 1=外部 ADC */
    double   actual_freq_hz;    /* 物理精确输出频率 = pinc * 50e6 / 2^32 */
} bx71_dds_state_t;

typedef struct bx71_hw bx71_hw_t;

BX71_HW_API bx71_hw_t *bx71_hw_open(bx71_hw_mode_t mode);
BX71_HW_API void       bx71_hw_close(bx71_hw_t *hw);
BX71_HW_API int        bx71_hw_get_caps(bx71_hw_t *hw, bx71_hw_caps_t *out);

/* 双精度频域复数乘 H[i] = Y[i] * inv[i]（超 32768 点自动分块） */
BX71_HW_API int bx71_hw_sweep_product(
    bx71_hw_t *hw,
    const double *input,
    double *output,
    uint32_t count);

/* 单精度流式复数 FFT（调用 Xilinx xfft v9.1 + AXI DMA，n 为 256..16384 的 2 的幂） */
BX71_HW_API int bx71_hw_fft_f32(
    bx71_hw_t *hw,
    const float *in_re_im,
    float *out_re_im,
    uint32_t n,
    int inverse);

/* 实时单边 RTA 功率谱（Hann 窗 + PL xfft，输出 n/2+1 点 dBFS） */
BX71_HW_API int bx71_hw_rta_spectrum_f32(
    bx71_hw_t *hw,
    const float *samples,
    float *mag_dbfs,
    uint32_t n);

/* 配置 50 MHz 官方 DDS 发生器与回环通道：
 *   freq_hz:        目标频率（支持 0.1 Hz .. 10 MHz，本次重点覆盖至 1 MHz）
 *   gain_norm:      归一化幅度 0.0 .. 1.0 FS（映射到 Q1.15: 0 .. 32767）
 *   sample_rate_hz: 期望捕获采样率（如 50000000 / 1000000 / 48000，自动取最近整数分频）
 *   loopback_sel:   0=内部数字回环, 1=预留外部 ADC */
BX71_HW_API int bx71_hw_dds_config(
    bx71_hw_t *hw,
    bx71_wave_type_t wave_type,
    double freq_hz,
    double gain_norm,
    uint32_t sample_rate_hz,
    int loopback_sel,
    bx71_dds_state_t *out_state);

/* 查询当前 DDS 物理配置状态 */
BX71_HW_API int bx71_hw_dds_get_state(bx71_hw_t *hw, bx71_dds_state_t *out_state);

/* 触发一次数字回环快照抓取，返回 count 个连续有符号 16-bit 样点（范围 [-32768, 32767]）
 * count 需为偶数且在 [64, 16384] 之间 */
BX71_HW_API int bx71_hw_dds_capture_i16(
    bx71_hw_t *hw,
    int16_t *out_samples,
    uint32_t count);

/* 切换 HDMI 彩条测试模式（1=彩条，0=Linux DRM VDMA 帧缓冲） */
BX71_HW_API int bx71_hw_hdmi_set_test_pattern(bx71_hw_t *hw, int enable);

BX71_HW_API const char *bx71_hw_last_error(const bx71_hw_t *hw);

#ifdef __cplusplus
}
#endif

#endif /* BX71_HW_H */
