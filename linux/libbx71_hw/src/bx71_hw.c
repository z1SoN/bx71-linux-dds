// 统一采集接口。硬件和仿真只提供双路样本与统计量，软件 FFT 和滤波状态由本层共用。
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

static int is_valid_preview_size(uint32_t n)
{
    return n >= BX71_HW_MIN_PREVIEW_POINTS && n <= BX71_HW_MAX_PREVIEW_POINTS && ((n & (n - 1u)) == 0u);
}

static void init_default_dds_state(bx71_hw_t *hw)
{
    hw->io.out[0]=(bx71_output_t){100000.,.8,0.,0.,0,0,0,0};
    hw->io.out[1]=(bx71_output_t){200000.,.5,0.,0.,0,0,0,0};
    hw->io.rate_hz = BX71_MONITOR_RATE_HZ;
    /* 默认物理配置：100 kHz 正弦波、0.8 FS 幅度、50 MSPS 内部数字回环 */
    hw->dds_state.wave_type      = BX71_WAVE_SINE;
    hw->dds_state.pinc           = (uint32_t)llround((100000.0 / BX71_HW_DDS_CLOCK_HZ) * 4294967296.0);
    hw->dds_state.sample_div     = 1u;
    hw->dds_state.sample_rate_hz = BX71_MONITOR_RATE_HZ;
    hw->dds_state.gain_q15       = 26214u;
    hw->dds_state.loopback_sel   = 0u;
    hw->dds_state.actual_freq_hz = (double)hw->dds_state.pinc * BX71_HW_DDS_CLOCK_HZ / 4294967296.0;
}

bx71_hw_t *bx71_hw_open(bx71_hw_mode_t mode)
{
    bx71_hw_t *hw = (bx71_hw_t *)calloc(1, sizeof(bx71_hw_t));
    if (!hw) return NULL;
    init_default_dds_state(hw);
    for (unsigned i=0; i<BX71_HW_BIQUAD_MAX_SLOTS; ++i) hw->biquad[i].gain=1.;

    if (mode == BX71_HW_MODE_HARDWARE) {
        if (bx71_hw_linux_init(hw) == 0)
            return hw;
        free(hw);
        return NULL;
    }

    if (mode != BX71_HW_MODE_SIM) {
        free(hw);
        return NULL;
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

void bx71_hw_rf_cancel_hook(bx71_hw_t *hw, int (*cancelled)(void *), void *context)
{
    if (hw) { hw->rf_cancelled = cancelled; hw->rf_cancel_context = context; }
}

static int valid_sequence_mode(const bx71_sequence_t *s)
{
    const unsigned mode = s->mode;
    const unsigned source = mode & (BX71_RF_PRBS | BX71_SEQ_TONE | BX71_SEQ_LIVE);
    const unsigned routing = BX71_SEQ_ROUTED | BX71_SEQ_OUT2 | BX71_SEQ_FIXTURE;
    const unsigned trigger = BX71_SEQ_RISING | BX71_SEQ_TRIGGER2;
    const unsigned known = BX71_RF_PRBS | BX71_RF_DELAY8_HALF | BX71_SEQ_TONE | BX71_SEQ_LIVE |
                           BX71_SEQ_STEREO | BX71_SEQ_INDEPENDENT | routing | trigger;
    if (mode & ~known) return 0;
    if (source ? (source & (source - 1)) != 0 : !s->wave) return 0;
    if ((mode & BX71_SEQ_STEREO) && (source || s->count > BX71_RF_MAX_SAMPLES / 2)) return 0;
    if (mode & BX71_SEQ_ROUTED) {
        if (mode & (BX71_SEQ_STEREO | BX71_SEQ_INDEPENDENT | BX71_SEQ_LIVE | trigger)) return 0;
    } else if (mode & (BX71_SEQ_OUT2 | BX71_SEQ_FIXTURE)) {
        return 0;
    }
    if ((mode & BX71_SEQ_TRIGGER2) && !(mode & BX71_SEQ_RISING)) return 0;
    if ((mode & BX71_SEQ_RISING) && source != BX71_SEQ_LIVE) return 0;
    return 1;
}

static int validate_sequence(bx71_hw_t *hw, const bx71_sequence_t *s, bx71_integrals_t *m)
{
    if (!hw || !s || !m || !hw->ops) return -1;
    if (!s->divisor || s->divisor > BX71_RF_SAMPLE_RATE_HZ || !s->count ||
        s->count > BX71_RF_MAX_SAMPLES || !valid_sequence_mode(s) ||
        s->settle_ticks > 4000000000u || !(s->gain >= 0 && s->gain <= 1) ||
        !(s->frequency_hz >= 0 && s->frequency_hz <= 25000000.0)) {
        bx71_hw_set_error(hw, "Invalid sequencer mode, length, clock or gain");
        return -1;
    }
    memset(m, 0, sizeof *m);
    return 0;
}

int bx71_hw_sequence(bx71_hw_t *hw, const bx71_sequence_t *s, int32_t *xy, bx71_integrals_t *m)
{
    if (!xy || validate_sequence(hw,s,m) || !hw->ops->sequence) return -1;
    return hw->ops->sequence(hw, s, xy, m);
}

int bx71_hw_tone_windows(bx71_hw_t *hw,const bx71_sequence_t *s,bx71_integrals_t *m,bx71_tone_windows_t *w)
{
    if (!w || validate_sequence(hw,s,m) || !hw->ops->tone_windows || !(s->mode & BX71_SEQ_TONE)) return -1;
    for (int ch=0;ch<2;ch++)
        if (!w->cut[ch][0] || w->cut[ch][0]>w->cut[ch][1] || w->cut[ch][1]>s->count) return -1;
    return hw->ops->tone_windows(hw,s,m,w);
}

int bx71_hw_tone_plan(bx71_hw_t *hw,const bx71_sequence_t *s,const double *hz,uint32_t n,
                      const bx71_tone_windows_t *w,bx71_tone_result_t *out)
{
    if (!out || !hz || !w || !n || n>32 || validate_sequence(hw,s,&out->total) ||
        !hw->ops->tone_plan || !(s->mode & BX71_SEQ_TONE)) return -1;
    for (int ch=0;ch<2;ch++)
        if (!w->cut[ch][0] || w->cut[ch][0]>w->cut[ch][1] || w->cut[ch][1]>s->count) return -1;
    for (uint32_t j=0;j<n;j++) if (!(hz[j]>0 && hz[j]<=25000000.0)) return -1;
    memset(out,0,n*sizeof(*out));
    return hw->ops->tone_plan(hw,s,hz,n,w,out);
}

int bx71_hw_io_get(bx71_hw_t *hw, bx71_io_t *config)
{
    if (!hw || !config) return -1;
    *config=hw->io;
    return 0;
}

int bx71_hw_io_set(bx71_hw_t *hw, const bx71_io_t *config, unsigned sync_mask)
{
    if (!hw || !config || !hw->ops->io_set) return -1;
    if(config->external) {
        bx71_hw_caps_t caps;
        if(config->external!=1 || bx71_hw_get_caps(hw,&caps) || !(caps.caps_flags&BX71_CAP_CONVERTER_IO)) {
            bx71_hw_set_error(hw,"No converter adapter in this build");
            return -1;
        }
    }
    if (config->rate_hz<1000 || config->rate_hz>BX71_MONITOR_RATE_HZ || sync_mask>3) {
        bx71_hw_set_error(hw,"Invalid shared sample rate or phase reset mask");
        return -1;
    }
    for (int i=0;i<2;++i) {
        const bx71_output_t *o=&config->out[i];
        if (!(o->hz>=.1 && o->hz<=25000000 && o->gain>=0 && o->gain<=1 &&
              o->offset>=-1 && o->offset<=1 && fabs(o->phase_deg)<=360 &&
              o->wave<=3 && o->enabled<=1 && o->dither<=1 && o->muted<=1)) {
            bx71_hw_set_error(hw,"Invalid OUT%d frequency, gain, offset, phase or waveform",i+1);
            return -1;
        }
    }
    if (hw->ops->io_set(hw,config,sync_mask)) return -1;
    hw->clip_valid=0;
    hw->io=*config;
    bx71_dds_state_t *d=&hw->dds_state;
    d->sample_div=(uint32_t)llround((double)BX71_MONITOR_RATE_HZ / config->rate_hz);
    d->sample_rate_hz=(uint32_t)llround((double)BX71_MONITOR_RATE_HZ / d->sample_div);
    d->wave_type=config->out[0].wave;
    d->gain_q15=(uint32_t)llround(config->out[0].gain*32767.);
    d->actual_freq_hz=config->out[0].hz;
    d->pinc=(uint32_t)llround(d->actual_freq_hz*(4294967296. / BX71_HW_DDS_CLOCK_HZ));
    return 0;
}

int bx71_hw_io_capture(bx71_hw_t *hw,int32_t *xy,unsigned count,bx71_capture_info_t *info)
{
    if (!hw || !xy || !info || count<64 || count>BX71_HW_MAX_CAP_SAMPLES ||
        !hw->ops->io_capture) return -1;
    return hw->ops->io_capture(hw,xy,count,info);
}

// 最近一次成功读取时的累计饱和计数，不能当作单帧计数。
int bx71_hw_monitor_clips(const bx71_hw_t *hw, uint32_t clips[2])
{
    if (!hw || !clips || !hw->clip_valid) return -1;
    clips[0]=hw->clips[0]; clips[1]=hw->clips[1];
    return 0;
}

int bx71_hw_dds_is_enabled(bx71_hw_t *hw)
{
    return hw ? (int)hw->io.out[0].enabled : -1;
}

int bx71_hw_dds_set_enabled(bx71_hw_t *hw, int enabled)
{
    if (!hw) return -1;
    bx71_io_t next=hw->io;
    next.out[0].enabled=!!enabled;
    return bx71_hw_io_set(hw,&next,0);
}

static int cpu_fft_f32(bx71_hw_t *hw, const float *in_re_im, float *out_re_im, uint32_t n, int inverse)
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
        /* 同一级的每组蝶形共用一套旋转因子。先按 k 分组，避免重复求三角函数，
         * 也无需为每个设备常驻一张旋转因子表。组内运算与舍入顺序不变。 */
        for (uint32_t k = 0; k < half; ++k) {
            const double theta = ang * (double)k;
            const float wr = (float)cos(theta);
            const float wi = (float)sin(theta);
            for (uint32_t i = 0; i < n; i += len) {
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

int bx71_hw_fft_f32(bx71_hw_t *hw, const float *in_re_im, float *out_re_im, uint32_t n, int inverse)
{
    if (!hw || !in_re_im || !out_re_im || !is_valid_preview_size(n)) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_fft_f32 (n must be power-of-two in [256, 16384])");
        return -1;
    }
#ifdef BX71_TEST_COUNTS
    ++hw->preview_calls[inverse!=0];
#endif
    return cpu_fft_f32(hw, in_re_im, out_re_im, n, inverse);
}

int bx71_hw_rta_spectrum_f32(bx71_hw_t *hw, const float *samples, float *mag_dbfs, uint32_t n)
{
    if (!hw || !samples || !mag_dbfs || !is_valid_preview_size(n)) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_rta_spectrum_f32");
        return -1;
    }
    // 预览使用原地 FP32 蝶形，一份复数缓冲即可。
    float *bins = (float *)malloc((size_t)n * 2u * sizeof(float));
    if (!bins) {
        bx71_hw_set_error(hw, "Out of memory in bx71_hw_rta_spectrum_f32");
        return -1;
    }

    /* 物理定标说明（单边 dBFS 功率谱）：
     *   1) 施加 Hann 窗 w[i] = 0.5 - 0.5*cos(2πi/N) 抑制非整周期截断带来的频谱泄漏；
     *   2) Hann 窗的相干增益 (Coherent Gain) = 0.5，即主峰幅度会缩水一半，因此需 ×2 补回；
     *   3) 实信号 FFT 能量平分在正/负频率两半边，单边显示时交流频点 (1..N/2-1) 再 ×2，
     *      合并系数即 ac_scale = 4.0 / N，直流与奈奎斯特频点 dc_scale = 2.0 / N；
     *   4) 最终 20*log10(mag) 使满量程 ±1.0 FS 正弦波的基波主峰严格等于 0.00 dBFS。 */
    const double step = 2.0 * M_PI / (double)n;
    for (uint32_t i = 0; i < n; ++i) {
        float w = (float)(0.5 - 0.5 * cos(step * (double)i));
        bins[2u * i]     = samples[i] * w;
        bins[2u * i + 1] = 0.0f;
    }

    int rc = bx71_hw_fft_f32(hw, bins, bins, n, 0);
    if (rc != 0) {
        free(bins);
        return rc;
    }

    const uint32_t half = n / 2u;
    const double dc_scale = 2.0 / (double)n;
    const double ac_scale = 4.0 / (double)n;
    for (uint32_t k = 0; k <= half; ++k) {
        double re = (double)bins[2u * k];
        double im = (double)bins[2u * k + 1u];
        double mag = sqrt(re * re + im * im) * ((k == 0u || k == half) ? dc_scale : ac_scale);
        mag_dbfs[k] = (mag > 1e-9) ? (float)(20.0 * log10(mag)) : -180.0f;
    }

    free(bins);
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
    if (!hw || loopback_sel) return -1;
    bx71_io_t cfg=hw->io;
    cfg.out[0].hz=freq_hz;
    cfg.out[0].wave=wave_type;
    cfg.out[0].gain=gain_norm;
    cfg.rate_hz=sample_rate_hz;
    if (bx71_hw_io_set(hw,&cfg,0)) return -1;
    if (out_state) *out_state=hw->dds_state;
    return 0;
}

int bx71_hw_dds_get_state(bx71_hw_t *hw, bx71_dds_state_t *out_state)
{
    if (!hw || !out_state) return -1;
    *out_state = hw->dds_state;
    return 0;
}

static int cpu_biquad_load(
    bx71_hw_t *hw,
    uint32_t slot_id,
    const bx71_biquad_section_t *sections,
    uint32_t num_sections,
    double overall_gain,
    int reset_state)
{
    bx71_filter_slot_t *sl = &hw->biquad[slot_id];
    sl->num_sections = num_sections;
    sl->gain = overall_gain;
    for (uint32_t s = 0; s < num_sections; ++s) {
        sl->secs[s] = sections[s];
        if (reset_state) {
            sl->z1[s] = 0.0;
            sl->z2[s] = 0.0;
        }
    }
    if (reset_state) {
        for (uint32_t s = num_sections; s < BX71_HW_BIQUAD_MAX_SECTIONS; ++s) {
            sl->z1[s] = 0.0;
            sl->z2[s] = 0.0;
        }
    }
    return 0;
}

static int cpu_biquad_reset(bx71_hw_t *hw, uint32_t first_slot, uint32_t num_slots)
{
    for (uint32_t k = 0; k < num_slots; ++k) {
        bx71_filter_slot_t *sl = &hw->biquad[first_slot + k];
        memset(sl->z1, 0, sizeof(sl->z1));
        memset(sl->z2, 0, sizeof(sl->z2));
    }
    return 0;
}

static int cpu_biquad_process_tdm(
    bx71_hw_t *hw,
    uint32_t first_slot,
    uint32_t num_slots,
    const double *in_planar,
    double *out_planar,
    uint32_t count)
{
    for (uint32_t k = 0; k < num_slots; ++k) {
        bx71_filter_slot_t *sl = &hw->biquad[first_slot + k];
        const double *src = in_planar + (size_t)k * count;
        double *dst       = out_planar + (size_t)k * count;
        for (uint32_t i = 0; i < count; ++i) {
            double x = src[i] * sl->gain;
            for (uint32_t s = 0; s < sl->num_sections; ++s) {
                const bx71_biquad_section_t *c = &sl->secs[s];
                double y = c->b0 * x + sl->z1[s];
                sl->z1[s] = c->b1 * x - c->a1 * y + sl->z2[s];
                sl->z2[s] = c->b2 * x - c->a2 * y;
                x = y;
            }
            dst[i] = x;
        }
    }
    return 0;
}

int bx71_hw_biquad_load(
    bx71_hw_t *hw,
    uint32_t slot_id,
    const bx71_biquad_section_t *sections,
    uint32_t num_sections,
    double overall_gain,
    int reset_state)
{
    if (!hw ||
        slot_id >= BX71_HW_BIQUAD_MAX_SLOTS ||
        num_sections > BX71_HW_BIQUAD_MAX_SECTIONS ||
        (num_sections > 0u && !sections)) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_biquad_load");
        return -1;
    }
    return cpu_biquad_load(hw, slot_id, sections, num_sections, overall_gain, reset_state ? 1 : 0);
}

int bx71_hw_biquad_reset(bx71_hw_t *hw, uint32_t first_slot, uint32_t num_slots)
{
    if (!hw ||
        num_slots == 0u || first_slot >= BX71_HW_BIQUAD_MAX_SLOTS || num_slots > BX71_HW_BIQUAD_MAX_SLOTS-first_slot) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_biquad_reset");
        return -1;
    }
    return cpu_biquad_reset(hw, first_slot, num_slots);
}

int bx71_hw_biquad_process(
    bx71_hw_t *hw,
    uint32_t slot_id,
    const double *in_samples,
    double *out_samples,
    uint32_t count)
{
    return bx71_hw_biquad_process_tdm(hw, slot_id, 1u, in_samples, out_samples, count);
}

int bx71_hw_biquad_process_tdm(
    bx71_hw_t *hw,
    uint32_t first_slot,
    uint32_t num_slots,
    const double *in_planar,
    double *out_planar,
    uint32_t count)
{
    if (!hw ||
        !in_planar || !out_planar || count == 0u ||
        num_slots == 0u || first_slot >= BX71_HW_BIQUAD_MAX_SLOTS || num_slots > BX71_HW_BIQUAD_MAX_SLOTS-first_slot) {
        bx71_hw_set_error(hw, "Invalid arguments to bx71_hw_biquad_process_tdm");
        return -1;
    }

    return cpu_biquad_process_tdm(hw, first_slot, num_slots, in_planar, out_planar, count);
}

const char *bx71_hw_last_error(const bx71_hw_t *hw)
{
    return hw ? hw->error : "Null handle";
}
