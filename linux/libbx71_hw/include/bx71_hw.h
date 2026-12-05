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
#define BX71_HW_MIN_PREVIEW_POINTS  256u
#define BX71_HW_MAX_PREVIEW_POINTS  16384u
/* 普通监视从 50 MS/s 抽取，有限记录直接使用下方 100 MHz RF 时基。
 * 监视器相位推进量以 50 MHz 计算。 */
#define BX71_MONITOR_RATE_HZ     50000000u
#define BX71_HW_DDS_CLOCK_HZ     ((double)BX71_MONITOR_RATE_HZ)
#define BX71_HW_MAX_CAP_SAMPLES  32768u
#define BX71_HW_BIQUAD_MAX_SLOTS    8u       /* 时分复用 Biquad 独立逻辑槽数 (Ch1/Ch2 主/残余/带通/IMD) */
#define BX71_HW_BIQUAD_MAX_SECTIONS 16u      /* 每槽最大级联二阶节数 (32 阶 IIR) */

#define BX71_PL_CAPS 0x00076be8u
#define BX71_PL_VERSION 0x00050200u

/* PL 能力位掩码（与 bx71_pl_ctrl 0x08 CAPABILITIES 寄存器逐位对应） */
#define BX71_CAP_DDS_LOOPBACK    (1u << 3)
#define BX71_CAP_RF_LOOPBACK     (1u << 5)
#define BX71_CAP_RF_DIVISOR      (1u << 6)
#define BX71_CAP_J3_RGB565      (1u << 7)
#define BX71_CAP_J3_TOUCH       (1u << 8)
#define BX71_CAP_STREAM_DMA     (1u << 9)
#define BX71_CAP_DUPLEX_Q31     (1u << 11)
#define BX71_CAP_CONVERTER_IO   (1u << 12)
#define BX71_CAP_FABRIC         (1u << 13)
#define BX71_CAP_TONE_WINDOWS   (1u << 14)  /* 双路积分前缀，最多三窗，无需 DMA */
#define BX71_CAP_TONE_PLAN      (1u << 16)  /* 每批 1..32 个同频段任务 */
#define BX71_CAP_TPDF32         (1u << 18)  /* 各路 NCO 在 Q31 量化前可加入 TPDF */
#define BX71_CAP_HALFBAND       (1u << 17)  /* 监视流在 100→50 MS/s 之前可限带 */
#define BX71_CAP_SIMULATED       (1u << 31)

#define BX71_RF_SAMPLE_RATE_HZ   100000000u
#define BX71_RF_MAX_SAMPLES      16384u
#define BX71_RF_PRBS             1u
#define BX71_SEQ_TONE            4u
#define BX71_SEQ_STEREO          8u
#define BX71_SEQ_INDEPENDENT    16u
#define BX71_SEQ_LIVE           32u
#define BX71_SEQ_RISING         64u
#define BX71_SEQ_ROUTED        128u
#define BX71_SEQ_OUT2          256u
#define BX71_SEQ_FIXTURE       512u
#define BX71_SEQ_TRIGGER2     1024u
#define BX71_RF_DELAY8_HALF      2u

typedef enum {
    BX71_HW_MODE_HARDWARE = 1, /* 强制真实 Zynq PL 硬件，失败返回 NULL */
    BX71_HW_MODE_SIM      = 2  /* 强制软件物理参考仿真器 */
} bx71_hw_mode_t;

typedef enum {
    BX71_WAVE_SINE     = 0, /* 双路数控振荡器查表正弦波 */
    BX71_WAVE_SQUARE   = 1, /* 相位最高位派生方波 */
    BX71_WAVE_TRIANGLE = 2, /* 相位折叠对称三角波 */
    BX71_WAVE_SAWTOOTH = 3  /* 相位线性锯齿波 */
} bx71_wave_type_t;

typedef struct {
    uint32_t magic;
    uint32_t pl_version;
    uint32_t caps_flags;
} bx71_hw_caps_t;

typedef struct {
    uint32_t wave_type;         /* bx71_wave_type_t */
    uint32_t pinc;              /* 监视器每个基准采样周期的相位增量，实际 NCO 使用 64 位 */
    uint32_t sample_div;        /* 采样抽取分频比 (>=1) */
    uint32_t sample_rate_hz;    /* 有效捕获采样率 = 50,000,000 / sample_div */
    uint32_t gain_q15;          /* 显示用 Q1.15 幅度 (0..32767) */
    uint32_t loopback_sel;      /* 0=内部数字回环, 1=外部 ADC */
    double   actual_freq_hz;    /* 当前发生器设定频率，单位为 Hz */
} bx71_dds_state_t;

typedef struct bx71_hw bx71_hw_t;

BX71_HW_API bx71_hw_t *bx71_hw_open(bx71_hw_mode_t mode);
BX71_HW_API void       bx71_hw_close(bx71_hw_t *hw);
BX71_HW_API int        bx71_hw_get_caps(bx71_hw_t *hw, bx71_hw_caps_t *out);

BX71_HW_API void bx71_hw_rf_cancel_hook(bx71_hw_t *hw, int (*cancelled)(void *), void *context);
/* Explicit generator switch. A successful configuration alone does not start output. */
BX71_HW_API int bx71_hw_dds_set_enabled(bx71_hw_t *hw, int enabled);
BX71_HW_API int bx71_hw_dds_is_enabled(bx71_hw_t *hw);

typedef struct {
    uint64_t stream_id, first_sample, produced, skipped;
} bx71_capture_info_t;

/* One shared conversion clock. Output levels and offsets use full-scale units. */
typedef struct {
    double hz, gain, offset, phase_deg;
    uint32_t wave, enabled, dither;
    uint32_t muted;  /* 通道总静音。保留激励 enabled 和 dither 的设定，重新开通道时恢复。 */
} bx71_output_t;
typedef struct {
    bx71_output_t out[2];
    uint32_t rate_hz;
    uint32_t external;
} bx71_io_t;
typedef struct {
    uint32_t count,divisor,mode,settle_ticks;
    double frequency_hz, gain;
    const int32_t *wave;
} bx71_sequence_t;
typedef struct {
    uint64_t first_tick,last_tick;
    double power[2],i[2],q[2],sum[2],minimum[2],maximum[2];
    double first_i,first_q;
} bx71_integrals_t;
typedef struct {
    uint32_t cut[2][2]; /* [通道][分界]，相对于记录起点的样本数 */
    double i[2][2],q[2][2],sum[2][2];
} bx71_tone_windows_t;
typedef struct { bx71_integrals_t total; bx71_tone_windows_t windows; } bx71_tone_result_t;
/* 按同一配置执行一批频率。每个结果属于一个输入频点，发生溢出/取消时整批丢弃。 */
BX71_HW_API int bx71_hw_tone_plan(bx71_hw_t *, const bx71_sequence_t *, const double *hz,
                                  uint32_t points, const bx71_tone_windows_t *, bx71_tone_result_t *);
BX71_HW_API int bx71_hw_tone_windows(bx71_hw_t *,const bx71_sequence_t *,bx71_integrals_t *,bx71_tone_windows_t *);
BX71_HW_API int bx71_hw_sequence(bx71_hw_t *, const bx71_sequence_t *,
                                  int32_t *xy,bx71_integrals_t *);
BX71_HW_API int bx71_hw_io_get(bx71_hw_t *hw, bx71_io_t *config);
BX71_HW_API int bx71_hw_io_set(bx71_hw_t *hw, const bx71_io_t *config, unsigned sync_mask);
/* count pairs, interleaved signed Q1.31. Both lanes share a single DMA read. */
BX71_HW_API int bx71_hw_io_capture(bx71_hw_t *hw, int32_t *xy, unsigned count,
                                   bx71_capture_info_t *info);

/* 仅在精密抽取流读取成功后有效，按物理 X、Y 排列。 */
BX71_HW_API int bx71_hw_monitor_clips(const bx71_hw_t *hw, uint32_t clips[2]);

/* 快速预览的 CPU 复数 FFT，实虚交错。 */
BX71_HW_API int bx71_hw_fft_f32(
    bx71_hw_t *hw,
    const float *in_re_im,
    float *out_re_im,
    uint32_t n,
    int inverse);

/* 实时单边 RTA 功率谱（Hann 窗 + CPU FFT，输出 n/2+1 点 dBFS） */
BX71_HW_API int bx71_hw_rta_spectrum_f32(
    bx71_hw_t *hw,
    const float *samples,
    float *mag_dbfs,
    uint32_t n);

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

typedef struct {
    double b0;
    double b1;
    double b2;
    double a1;
    double a2;
} bx71_biquad_section_t;

/* 向指定逻辑槽 (0..7) 加载 0..16 节双精度 Biquad 系数与总增益；reset_state!=0 同时清零 Z1/Z2 */
BX71_HW_API int bx71_hw_biquad_load(
    bx71_hw_t *hw,
    uint32_t slot_id,
    const bx71_biquad_section_t *sections,
    uint32_t num_sections,
    double overall_gain,
    int reset_state);

/* 清零连续多槽 [first_slot .. first_slot + num_slots - 1] 的片上延迟状态 Z1/Z2 */
BX71_HW_API int bx71_hw_biquad_reset(
    bx71_hw_t *hw,
    uint32_t first_slot,
    uint32_t num_slots);

/* 单槽连续流式滤波（跨块保留各节延迟状态） */
BX71_HW_API int bx71_hw_biquad_process(
    bx71_hw_t *hw,
    uint32_t slot_id,
    const double *in_samples,
    double *out_samples,
    uint32_t count);

/* 多通道 CPU 滤波（Planar 布局：第 k 槽数据位于 [k*count .. (k+1)*count-1]） */
BX71_HW_API int bx71_hw_biquad_process_tdm(
    bx71_hw_t *hw,
    uint32_t first_slot,
    uint32_t num_slots,
    const double *in_planar,
    double *out_planar,
    uint32_t count);

BX71_HW_API const char *bx71_hw_last_error(const bx71_hw_t *hw);

#ifdef __cplusplus
}
#endif

#endif /* BX71_HW_H */
