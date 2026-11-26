#include "bx71_hw_internal.h"

#ifndef __linux__
/* Non-Linux hosts (Windows/macOS) compile cleanly and fall back to simulation. */
int bx71_hw_linux_init(bx71_hw_t *hw)
{
    bx71_hw_set_error(hw, "Zynq UIO/DMA hardware backend is only available on Linux");
    return -1;
}
#else

#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* bx71_pl_ctrl (0x43C4_0000) register offsets */
#define CTRL_MAGIC          0x00u
#define CTRL_VERSION        0x04u
#define CTRL_CAPS           0x08u
#define CTRL_FFT_CFG_DATA   0x0Cu
#define CTRL_FFT_CFG_CTRL   0x10u
#define CTRL_HDMI_CTRL      0x14u
#define CTRL_STATUS         0x18u
#define CTRL_DDS_PINC       0x20u
#define CTRL_DDS_CTRL       0x24u
#define CTRL_DDS_SAMPLE_DIV 0x28u
#define CTRL_CAP_LEN        0x2Cu
#define CTRL_CAP_CTRL       0x30u

/* sweep_product HLS (0x43C0_0000) register offsets */
#define PROD_AP_CTRL      0x00u
#define PROD_IN_LO        0x10u
#define PROD_IN_HI        0x14u
#define PROD_OUT_LO       0x1Cu
#define PROD_OUT_HI       0x20u
#define PROD_COUNT        0x28u
#define AP_START          0x01u
#define AP_DONE           0x02u
#define AP_IDLE           0x04u

/* Xilinx AXI DMA Simple Mode (0x43C1_0000) register offsets */
#define DMA_MM2S_DMACR    0x00u
#define DMA_MM2S_DMASR    0x04u
#define DMA_MM2S_SA       0x18u
#define DMA_MM2S_LENGTH   0x28u
#define DMA_S2MM_DMACR    0x30u
#define DMA_S2MM_DMASR    0x34u
#define DMA_S2MM_DA       0x48u
#define DMA_S2MM_LENGTH   0x58u

#define DMA_CR_RS         (1u << 0)
#define DMA_CR_RESET      (1u << 2)
#define DMA_CR_IOC_IRQEN  (1u << 12)
#define DMA_SR_HALTED     (1u << 0)
#define DMA_SR_IDLE       (1u << 1)
#define DMA_SR_IOC_IRQ    (1u << 12)
#define DMA_SR_ERR_MASK   0x00000770u

/* Buffer partitioning inside a >= 2 MiB u-dma-buf region:
 *   [0x000000 .. 0x0FFFFF] 1 MiB input  (max 32768 * 32B = 1 MiB for product, or 16384 * 8B = 128 KiB for xfft)
 *   [0x100000 .. 0x17FFFF] 512 KiB output (max 32768 * 16B = 512 KiB for product, or 128 KiB for xfft) */
#define DMA_IN_OFFSET     0x000000u
#define DMA_OUT_OFFSET    0x100000u
#define DMA_MIN_BYTES     0x180000u

typedef struct {
    int fd;
    volatile uint32_t *regs;
    size_t map_size;
} uio_dev_t;

typedef struct {
    pthread_mutex_t lock;
    uio_dev_t ctrl;
    uio_dev_t product;
    uio_dev_t dma_fft;
    uio_dev_t dma_cap;
    int dmabuf_fd;
    uint8_t *dmabuf_virt;
    uint32_t dmabuf_phys;
    size_t dmabuf_size;
    char dmabuf_name[64];
    int use_cache_sync;
    uint32_t caps_flags;
    uint32_t pl_version;
} linux_hw_t;

static inline uint32_t reg_rd(volatile uint32_t *base, uint32_t offset)
{
    return base[offset >> 2];
}

static inline void reg_wr(volatile uint32_t *base, uint32_t offset, uint32_t val)
{
    base[offset >> 2] = val;
}

static inline void dma_barrier(void)
{
#if defined(__arm__) || defined(__aarch64__)
    __asm__ volatile("dsb sy" ::: "memory");
#else
    __sync_synchronize();
#endif
}

static uint64_t monotonic_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static int read_sysfs_str(const char *path, char *buf, size_t size)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    ssize_t n = read(fd, buf, size - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
        buf[--n] = '\0';
    return 0;
}

static int write_sysfs_str(const char *path, const char *val)
{
    int fd = open(path, O_WRONLY);
    if (fd < 0) return -1;
    ssize_t n = write(fd, val, strlen(val));
    close(fd);
    return n > 0 ? 0 : -1;
}

static int open_uio_by_name(const char *env_key, const char *target_name, uio_dev_t *out)
{
    out->fd = -1;
    out->regs = NULL;
    out->map_size = 0x10000u;

    char dev_path[128] = {0};
    const char *env = getenv(env_key);
    if (env && env[0]) {
        snprintf(dev_path, sizeof(dev_path), "%s", env);
    } else {
        DIR *dir = opendir("/sys/class/uio");
        if (!dir) return -1;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL) {
            if (strncmp(ent->d_name, "uio", 3) != 0) continue;
            char name_path[256], name_val[128];
            snprintf(name_path, sizeof(name_path), "/sys/class/uio/%s/name", ent->d_name);
            if (read_sysfs_str(name_path, name_val, sizeof(name_val)) == 0 &&
                strcmp(name_val, target_name) == 0) {
                snprintf(dev_path, sizeof(dev_path), "/dev/%s", ent->d_name);
                char size_path[256], size_val[64];
                snprintf(size_path, sizeof(size_path), "/sys/class/uio/%s/maps/map0/size", ent->d_name);
                if (read_sysfs_str(size_path, size_val, sizeof(size_val)) == 0) {
                    unsigned long sz = strtoul(size_val, NULL, 0);
                    if (sz >= 0x1000u) out->map_size = (size_t)sz;
                }
                break;
            }
        }
        closedir(dir);
    }

    if (!dev_path[0]) return -1;
    out->fd = open(dev_path, O_RDWR | O_SYNC);
    if (out->fd < 0) return -1;
    void *p = mmap(NULL, out->map_size, PROT_READ | PROT_WRITE, MAP_SHARED, out->fd, 0);
    if (p == MAP_FAILED) {
        close(out->fd);
        out->fd = -1;
        return -1;
    }
    out->regs = (volatile uint32_t *)p;
    return 0;
}

static void close_uio(uio_dev_t *u)
{
    if (u->regs) {
        munmap((void *)u->regs, u->map_size);
        u->regs = NULL;
    }
    if (u->fd >= 0) {
        close(u->fd);
        u->fd = -1;
    }
}

static void dmabuf_sync_to_device(linux_hw_t *st, uint32_t offset, uint32_t size)
{
    if (!st->use_cache_sync) {
        dma_barrier();
        return;
    }
    char path[160], val[64];
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_offset", st->dmabuf_name);
    snprintf(val, sizeof(val), "%u", offset);
    write_sysfs_str(path, val);
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_size", st->dmabuf_name);
    snprintf(val, sizeof(val), "%u", size);
    write_sysfs_str(path, val);
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_direction", st->dmabuf_name);
    write_sysfs_str(path, "1"); /* DMA_TO_DEVICE */
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_for_device", st->dmabuf_name);
    write_sysfs_str(path, "1");
    dma_barrier();
}

static void dmabuf_sync_to_cpu(linux_hw_t *st, uint32_t offset, uint32_t size)
{
    dma_barrier();
    if (!st->use_cache_sync) return;
    char path[160], val[64];
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_offset", st->dmabuf_name);
    snprintf(val, sizeof(val), "%u", offset);
    write_sysfs_str(path, val);
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_size", st->dmabuf_name);
    snprintf(val, sizeof(val), "%u", size);
    write_sysfs_str(path, val);
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_direction", st->dmabuf_name);
    write_sysfs_str(path, "2"); /* DMA_FROM_DEVICE */
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_for_cpu", st->dmabuf_name);
    write_sysfs_str(path, "1");
}

static int reset_axi_dma(volatile uint32_t *dma)
{
    reg_wr(dma, DMA_MM2S_DMACR, DMA_CR_RESET);
    reg_wr(dma, DMA_S2MM_DMACR, DMA_CR_RESET);
    uint64_t deadline = monotonic_ms() + 200u;
    while ((reg_rd(dma, DMA_MM2S_DMACR) & DMA_CR_RESET) ||
           (reg_rd(dma, DMA_S2MM_DMACR) & DMA_CR_RESET)) {
        if (monotonic_ms() >= deadline) return -1;
    }
    return 0;
}

/* S2MM-only reset for axi_dma_cap (which has no MM2S channel). */
static int reset_axi_dma_s2mm(volatile uint32_t *dma)
{
    reg_wr(dma, DMA_S2MM_DMACR, DMA_CR_RESET);
    uint64_t deadline = monotonic_ms() + 200u;
    while (reg_rd(dma, DMA_S2MM_DMACR) & DMA_CR_RESET) {
        if (monotonic_ms() >= deadline) return -1;
    }
    return 0;
}

static void linux_close(bx71_hw_t *hw)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    if (!st) return;
    if (st->dmabuf_virt) munmap(st->dmabuf_virt, st->dmabuf_size);
    if (st->dmabuf_fd >= 0) close(st->dmabuf_fd);
    close_uio(&st->dma_cap);
    close_uio(&st->dma_fft);
    close_uio(&st->product);
    close_uio(&st->ctrl);
    pthread_mutex_destroy(&st->lock);
    free(st);
    hw->impl = NULL;
}

static int linux_get_caps(bx71_hw_t *hw, bx71_hw_caps_t *out)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    pthread_mutex_lock(&st->lock);
    out->magic             = BX71_PL_MAGIC;
    out->pl_version        = st->pl_version;
    out->caps_flags        = st->caps_flags;
    out->max_sweep_rows    = (st->caps_flags & BX71_CAP_SWEEP_PRODUCT) ? BX71_HW_MAX_SWEEP_ROWS : 0u;
    out->min_xfft_points   = (st->caps_flags & BX71_CAP_XFFT_F32) ? BX71_HW_MIN_XFFT_POINTS : 0u;
    out->max_xfft_points   = (st->caps_flags & BX71_CAP_XFFT_F32) ? BX71_HW_MAX_XFFT_POINTS : 0u;
    out->hdmi_locked       = st->ctrl.regs ? (reg_rd(st->ctrl.regs, CTRL_STATUS) & 1u) : 0u;
    out->hdmi_test_pattern = st->ctrl.regs ? (reg_rd(st->ctrl.regs, CTRL_HDMI_CTRL) & 1u) : 0u;
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int linux_sweep_product(bx71_hw_t *hw, const double *input, double *output, uint32_t count)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    if (!st->product.regs) {
        /* Graceful fallback on CPU if PL bitstream omitted sweep_product. */
        for (uint32_t i = 0; i < count; ++i) {
            const double yr = input[4u * i + 0u], yi = input[4u * i + 1u];
            const double ir = input[4u * i + 2u], ii = input[4u * i + 3u];
            output[2u * i + 0u] = yr * ir - yi * ii;
            output[2u * i + 1u] = yr * ii + yi * ir;
        }
        return 0;
    }

    pthread_mutex_lock(&st->lock);
    uint64_t deadline = monotonic_ms() + 2000u;
    while (!(reg_rd(st->product.regs, PROD_AP_CTRL) & AP_IDLE)) {
        if (monotonic_ms() >= deadline) {
            pthread_mutex_unlock(&st->lock);
            bx71_hw_set_error(hw, "sweep_product timed out waiting for AP_IDLE");
            return -1;
        }
    }

    const uint32_t in_bytes  = count * 4u * (uint32_t)sizeof(double);
    const uint32_t out_bytes = count * 2u * (uint32_t)sizeof(double);
    memcpy(st->dmabuf_virt + DMA_IN_OFFSET, input, in_bytes);
    dmabuf_sync_to_device(st, DMA_IN_OFFSET, in_bytes);

    reg_wr(st->product.regs, PROD_IN_LO,  st->dmabuf_phys + DMA_IN_OFFSET);
    reg_wr(st->product.regs, PROD_IN_HI,  0u);
    reg_wr(st->product.regs, PROD_OUT_LO, st->dmabuf_phys + DMA_OUT_OFFSET);
    reg_wr(st->product.regs, PROD_OUT_HI, 0u);
    reg_wr(st->product.regs, PROD_COUNT,  count);
    dma_barrier();
    reg_wr(st->product.regs, PROD_AP_CTRL, AP_START);

    deadline = monotonic_ms() + 2000u;
    while (!(reg_rd(st->product.regs, PROD_AP_CTRL) & AP_DONE)) {
        if (monotonic_ms() >= deadline) {
            pthread_mutex_unlock(&st->lock);
            bx71_hw_set_error(hw, "sweep_product timed out waiting for AP_DONE");
            return -1;
        }
    }

    dmabuf_sync_to_cpu(st, DMA_OUT_OFFSET, out_bytes);
    memcpy(output, st->dmabuf_virt + DMA_OUT_OFFSET, out_bytes);
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int linux_fft_f32(bx71_hw_t *hw, const float *in_re_im, float *out_re_im, uint32_t n, int inverse)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    if (!st->dma_fft.regs || !st->ctrl.regs) {
        bx71_hw_set_error(hw, "PL xfft / axi_dma_fft UIO devices are not mapped");
        return -1;
    }

    uint32_t nfft = 0;
    for (uint32_t t = n; t > 1u; t >>= 1) ++nfft;

    pthread_mutex_lock(&st->lock);

    /* 1. Send runtime configuration beat (NFFT + FWD/INV) to xfft s_axis_config. */
    const uint32_t cfg_word = (nfft & 0x1Fu) | (inverse ? 0u : (1u << 8));
    reg_wr(st->ctrl.regs, CTRL_FFT_CFG_DATA, cfg_word);
    reg_wr(st->ctrl.regs, CTRL_FFT_CFG_CTRL, 1u);
    uint64_t deadline = monotonic_ms() + 500u;
    while (reg_rd(st->ctrl.regs, CTRL_FFT_CFG_CTRL) & 1u) {
        if (monotonic_ms() >= deadline) {
            pthread_mutex_unlock(&st->lock);
            bx71_hw_set_error(hw, "xfft config handshake timed out");
            return -1;
        }
    }

    /* 2. Copy input samples into DMA buffer and flush cache. */
    const uint32_t bytes = n * 2u * (uint32_t)sizeof(float);
    memcpy(st->dmabuf_virt + DMA_IN_OFFSET, in_re_im, bytes);
    dmabuf_sync_to_device(st, DMA_IN_OFFSET, bytes);

    /* 3. Clear any prior IRQ/status bits and arm S2MM before MM2S. */
    reg_wr(st->dma_fft.regs, DMA_S2MM_DMASR, DMA_SR_IOC_IRQ | DMA_SR_ERR_MASK);
    reg_wr(st->dma_fft.regs, DMA_MM2S_DMASR, DMA_SR_IOC_IRQ | DMA_SR_ERR_MASK);
    reg_wr(st->dma_fft.regs, DMA_S2MM_DMACR, DMA_CR_RS | DMA_CR_IOC_IRQEN);
    reg_wr(st->dma_fft.regs, DMA_MM2S_DMACR, DMA_CR_RS | DMA_CR_IOC_IRQEN);

    reg_wr(st->dma_fft.regs, DMA_S2MM_DA, st->dmabuf_phys + DMA_OUT_OFFSET);
    reg_wr(st->dma_fft.regs, DMA_S2MM_LENGTH, bytes);
    reg_wr(st->dma_fft.regs, DMA_MM2S_SA, st->dmabuf_phys + DMA_IN_OFFSET);
    dma_barrier();
    reg_wr(st->dma_fft.regs, DMA_MM2S_LENGTH, bytes);

    /* 4. Wait for S2MM completion (supports both IRQ and register poll). */
    deadline = monotonic_ms() + 2000u;
    int ok = 0;
    while (monotonic_ms() < deadline) {
        uint32_t sr = reg_rd(st->dma_fft.regs, DMA_S2MM_DMASR);
        if (sr & DMA_SR_ERR_MASK) {
            reset_axi_dma(st->dma_fft.regs);
            pthread_mutex_unlock(&st->lock);
            bx71_hw_set_error(hw, "axi_dma_fft S2MM error status=0x%08x", sr);
            return -1;
        }
        if ((sr & DMA_SR_IOC_IRQ) && (sr & DMA_SR_IDLE)) {
            reg_wr(st->dma_fft.regs, DMA_S2MM_DMASR, DMA_SR_IOC_IRQ);
            reg_wr(st->dma_fft.regs, DMA_MM2S_DMASR, DMA_SR_IOC_IRQ);
            ok = 1;
            break;
        }
    }

    if (!ok) {
        reset_axi_dma(st->dma_fft.regs);
        pthread_mutex_unlock(&st->lock);
        bx71_hw_set_error(hw, "axi_dma_fft timed out waiting for xfft completion");
        return -1;
    }

    dmabuf_sync_to_cpu(st, DMA_OUT_OFFSET, bytes);
    memcpy(out_re_im, st->dmabuf_virt + DMA_OUT_OFFSET, bytes);
    pthread_mutex_unlock(&st->lock);

    /* Xilinx xfft float32 IFFT is unscaled; normalize by 1/N to match standard IFFT. */
    if (inverse) {
        const float inv_n = 1.0f / (float)n;
        for (uint32_t i = 0; i < 2u * n; ++i)
            out_re_im[i] *= inv_n;
    }
    return 0;
}

static int linux_hdmi_set_test_pattern(bx71_hw_t *hw, int enable)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    if (!st->ctrl.regs) {
        bx71_hw_set_error(hw, "bx71_pl_ctrl UIO device is not mapped");
        return -1;
    }
    pthread_mutex_lock(&st->lock);
    reg_wr(st->ctrl.regs, CTRL_HDMI_CTRL, enable ? 1u : 0u);
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int linux_dds_apply(bx71_hw_t *hw, const bx71_dds_state_t *cfg)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    if (!st->ctrl.regs) {
        bx71_hw_set_error(hw, "bx71_pl_ctrl UIO device is not mapped");
        return -1;
    }
    pthread_mutex_lock(&st->lock);
    uint32_t ctrl_word = (cfg->wave_type & 3u) | (1u << 2) |
                         ((cfg->loopback_sel & 1u) << 3) |
                         ((cfg->gain_q15 & 0xFFFFu) << 4);
    reg_wr(st->ctrl.regs, CTRL_DDS_CTRL, ctrl_word);
    reg_wr(st->ctrl.regs, CTRL_DDS_SAMPLE_DIV, cfg->sample_div);
    reg_wr(st->ctrl.regs, CTRL_DDS_PINC, cfg->pinc); /* 写入即触发官方 DDS Compiler 频率字握手 */
    dma_barrier();
    /* 等待 m_axis_dds_cfg_tvalid (CTRL_CAP_CTRL bit2) 握手进入异步 FIFO -> 官方 DDS */
    uint64_t deadline = monotonic_ms() + 100u;
    while (reg_rd(st->ctrl.regs, CTRL_CAP_CTRL) & (1u << 2)) {
        if (monotonic_ms() >= deadline) {
            pthread_mutex_unlock(&st->lock);
            bx71_hw_set_error(hw, "DDS PINC config handshake timed out");
            return -1;
        }
    }
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static int linux_dds_capture_i16(bx71_hw_t *hw, int16_t *out_samples, uint32_t count)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    if (!st->dma_cap.regs || !st->ctrl.regs) {
        bx71_hw_set_error(hw, "axi_dma_cap or bx71_pl_ctrl UIO device is not mapped");
        return -1;
    }

    const uint32_t bytes = count * (uint32_t)sizeof(int16_t);
    pthread_mutex_lock(&st->lock);

    /* 1. 先配置并启动 AXI DMA S2MM 接收通道，防止数据流先到造成 FIFO 溢流 */
    reg_wr(st->dma_cap.regs, DMA_S2MM_DMASR, DMA_SR_IOC_IRQ | DMA_SR_ERR_MASK);
    reg_wr(st->dma_cap.regs, DMA_S2MM_DMACR, DMA_CR_RS | DMA_CR_IOC_IRQEN);
    reg_wr(st->dma_cap.regs, DMA_S2MM_DA, st->dmabuf_phys + DMA_OUT_OFFSET);
    reg_wr(st->dma_cap.regs, DMA_S2MM_LENGTH, bytes);

    /* 2. 写入抓取点数并翻转启动一次快照捕获 */
    reg_wr(st->ctrl.regs, CTRL_CAP_LEN, count);
    dma_barrier();
    reg_wr(st->ctrl.regs, CTRL_CAP_CTRL, 1u);

    /* 3. 等待 S2MM DMA 收到 TLAST 完成整帧写入 DDR */
    uint64_t deadline = monotonic_ms() + 1500u;
    int ok = 0;
    while (monotonic_ms() < deadline) {
        uint32_t sr = reg_rd(st->dma_cap.regs, DMA_S2MM_DMASR);
        if (sr & DMA_SR_ERR_MASK) {
            reset_axi_dma_s2mm(st->dma_cap.regs);
            pthread_mutex_unlock(&st->lock);
            bx71_hw_set_error(hw, "axi_dma_cap S2MM error status=0x%08x", sr);
            return -1;
        }
        if ((sr & DMA_SR_IOC_IRQ) && (sr & DMA_SR_IDLE)) {
            reg_wr(st->dma_cap.regs, DMA_S2MM_DMASR, DMA_SR_IOC_IRQ);
            ok = 1;
            break;
        }
    }
    if (!ok) {
        reset_axi_dma_s2mm(st->dma_cap.regs);
        pthread_mutex_unlock(&st->lock);
        bx71_hw_set_error(hw, "axi_dma_cap timed out waiting for loopback snapshot");
        return -1;
    }

    dmabuf_sync_to_cpu(st, DMA_OUT_OFFSET, bytes);
    memcpy(out_samples, st->dmabuf_virt + DMA_OUT_OFFSET, bytes);
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static const bx71_hw_ops_t k_linux_ops = {
    linux_close,
    linux_get_caps,
    linux_sweep_product,
    linux_fft_f32,
    linux_hdmi_set_test_pattern,
    linux_dds_apply,
    linux_dds_capture_i16
};

int bx71_hw_linux_init(bx71_hw_t *hw)
{
    linux_hw_t *st = (linux_hw_t *)calloc(1, sizeof(linux_hw_t));
    if (!st) return -1;
    st->ctrl.fd = st->product.fd = st->dma_fft.fd = st->dma_cap.fd = st->dmabuf_fd = -1;
    pthread_mutex_init(&st->lock, NULL);

    int has_ctrl    = (open_uio_by_name("BX71_UIO_CTRL", "bx71_pl_ctrl", &st->ctrl) == 0);
    int has_product = (open_uio_by_name("BX71_UIO", "sweep_product", &st->product) == 0);
    int has_dma_fft = (open_uio_by_name("BX71_UIO_DMA_FFT", "axi_dma_fft", &st->dma_fft) == 0);
    int has_dma_cap = (open_uio_by_name("BX71_UIO_DMA_CAP", "axi_dma_cap", &st->dma_cap) == 0);

    if (!has_ctrl && !has_product) {
        bx71_hw_set_error(hw, "No BX71 UIO devices found in /sys/class/uio");
        hw->impl = st;
        linux_close(hw);
        return -1;
    }

    if (has_ctrl) {
        uint32_t magic = reg_rd(st->ctrl.regs, CTRL_MAGIC);
        if (magic != BX71_PL_MAGIC) {
            bx71_hw_set_error(hw, "Unexpected bx71_pl_ctrl magic 0x%08x", magic);
            hw->impl = st;
            linux_close(hw);
            return -1;
        }
        st->pl_version = reg_rd(st->ctrl.regs, CTRL_VERSION);
        st->caps_flags = reg_rd(st->ctrl.regs, CTRL_CAPS);
    } else {
        st->pl_version = 0x00010000u;
        st->caps_flags = has_product ? BX71_CAP_SWEEP_PRODUCT : 0u;
    }

    if (!has_product) st->caps_flags &= ~BX71_CAP_SWEEP_PRODUCT;
    if (!has_dma_fft) st->caps_flags &= ~BX71_CAP_XFFT_F32;
    if (!has_dma_cap) st->caps_flags &= ~BX71_CAP_DDS_LOOPBACK;

    /* Open contiguous DMA buffer:
     *   1) Prefer u-dma-buf (/dev/udmabuf0) if driver is loaded.
     *   2) Otherwise fall back to /dev/mem at reserved top-of-DDR (default 0x1E000000,
     *      paired with kernel bootargs mem=480M on 512 MiB BX71 DDR3, uncached O_SYNC). */
    const char *buf_name = getenv("BX71_UDMABUF");
    if (!buf_name || !buf_name[0]) buf_name = "udmabuf0";
    snprintf(st->dmabuf_name, sizeof(st->dmabuf_name), "%s", buf_name);

    char path[160], val[64];
    snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/phys_addr", st->dmabuf_name);
    if (read_sysfs_str(path, val, sizeof(val)) == 0) {
        st->dmabuf_phys = (uint32_t)strtoul(val, NULL, 0);

        snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/size", st->dmabuf_name);
        if (read_sysfs_str(path, val, sizeof(val)) != 0) {
            bx71_hw_set_error(hw, "Failed to read %s", path);
            hw->impl = st;
            linux_close(hw);
            return -1;
        }
        st->dmabuf_size = (size_t)strtoul(val, NULL, 0);
        if (st->dmabuf_size < DMA_MIN_BYTES) {
            bx71_hw_set_error(hw, "u-dma-buf %s is too small (%zu < %u bytes)",
                              st->dmabuf_name, st->dmabuf_size, DMA_MIN_BYTES);
            hw->impl = st;
            linux_close(hw);
            return -1;
        }

        /* Prefer cached mapping with explicit sync_for_device/sync_for_cpu; fall back to O_SYNC. */
        snprintf(path, sizeof(path), "/sys/class/u-dma-buf/%s/sync_mode", st->dmabuf_name);
        int sync_mode = 0;
        if (read_sysfs_str(path, val, sizeof(val)) == 0)
            sync_mode = atoi(val);
        st->use_cache_sync = (sync_mode == 0 || sync_mode == 4); /* cached modes */

        snprintf(path, sizeof(path), "/dev/%s", st->dmabuf_name);
        int open_flags = O_RDWR | (st->use_cache_sync ? 0 : O_SYNC);
        st->dmabuf_fd = open(path, open_flags);
        if (st->dmabuf_fd < 0) {
            bx71_hw_set_error(hw, "Failed to open %s: %s", path, strerror(errno));
            hw->impl = st;
            linux_close(hw);
            return -1;
        }

        void *vm = mmap(NULL, st->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, st->dmabuf_fd, 0);
        if (vm == MAP_FAILED) {
            bx71_hw_set_error(hw, "Failed to mmap %s", path);
            hw->impl = st;
            linux_close(hw);
            return -1;
        }
        st->dmabuf_virt = (uint8_t *)vm;
    } else {
        /* Reserved physical DDR DMA pool via /dev/mem (uncached O_SYNC, zero cache incoherency). */
        const char *phys_env = getenv("BX71_DEVMEM_PHYS");
        uint32_t phys = (phys_env && phys_env[0]) ? (uint32_t)strtoul(phys_env, NULL, 0) : 0x1E000000u;
        st->dmabuf_phys = phys;
        st->dmabuf_size = 0x00400000u; /* 4 MiB */
        st->use_cache_sync = 0;
        st->dmabuf_fd = open("/dev/mem", O_RDWR | O_SYNC);
        if (st->dmabuf_fd < 0) {
            bx71_hw_set_error(hw, "Neither u-dma-buf nor /dev/mem is accessible: %s", strerror(errno));
            hw->impl = st;
            linux_close(hw);
            return -1;
        }
        void *vm = mmap(NULL, st->dmabuf_size, PROT_READ | PROT_WRITE, MAP_SHARED, st->dmabuf_fd, (off_t)phys);
        if (vm == MAP_FAILED) {
            bx71_hw_set_error(hw, "Failed to mmap /dev/mem at 0x%08x: %s", phys, strerror(errno));
            hw->impl = st;
            linux_close(hw);
            return -1;
        }
        st->dmabuf_virt = (uint8_t *)vm;
    }

    if (has_dma_fft && reset_axi_dma(st->dma_fft.regs) != 0) {
        bx71_hw_set_error(hw, "Failed to reset axi_dma_fft");
        hw->impl = st;
        linux_close(hw);
        return -1;
    }
    if (has_dma_cap && reset_axi_dma_s2mm(st->dma_cap.regs) != 0) {
        bx71_hw_set_error(hw, "Failed to reset axi_dma_cap");
        hw->impl = st;
        linux_close(hw);
        return -1;
    }

    hw->ops  = &k_linux_ops;
    hw->impl = st;
    if (has_ctrl && has_dma_cap) {
        /* 推送一次默认 PINC 握手，确保官方 DDS Compiler 上电即处于输出就绪态 */
        (void)linux_dds_apply(hw, &hw->dds_state);
    }
    return 0;
}
#endif /* __linux__ */
