/* ============================================================================
 * bx71_hw_linux.c — Zynq-7020 Linux 真实硬件后端（UIO 寄存器映射 + 物理 DMA 内存）
 *
 * 物理工作机制：
 *   1. 按物理基地址匹配 UIO，先验证版本与能力字再操作 DMA。
 *   2. 数据面（Data Plane）：
 *      FPGA 的 AXI DMA 只能读写“物理地址连续”的 DDR3 内存，不认 Linux 虚拟地址。
 *      本后端支持两种连续物理内存来源：
 *        - 优先：u-dma-buf (/dev/udmabuf0) 分配的 CMA 连续内存 + 显式 Cache 刷写；
 *        - 回退：通过 bootargs mem=480M 在 512 MiB DDR3 顶端预留 32 MiB 物理区
 *                (0x1E00_0000 .. 0x1FFF_FFFF)，用 /dev/mem + O_SYNC 非缓存映射直接共享，
 *                CPU 写入立即落 DDR3、DMA 写入立即可见，完全消除 Cache 一致性隐患。
 *   3. 内存屏障（dma_barrier -> ARM "dsb sy"）：
 *      防止 Cortex-A9 乱序发射把“启动 DMA 寄存器写”排到“数据写 DDR”之前。
 * ============================================================================ */

#ifdef __linux__
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#endif
#include "bx71_hw_internal.h"

#ifndef __linux__
/* Non-Linux hosts (Windows/macOS) compile cleanly and fall back to simulation. */
int bx71_hw_linux_init(bx71_hw_t *hw)
{
    bx71_hw_set_error(hw, "Zynq UIO/DMA hardware backend is only available on Linux");
    return -1;
}
#else

#include "pair_ring.h"
#include <dirent.h>
#include <math.h>
#include <sys/file.h>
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
#define CTRL_CONFIG_WORD       0x20u
#define CTRL_DDS_SAMPLE_DIV 0x28u
#define CTRL_CAP_LEN        0x2Cu
#define CTRL_CAP_CTRL       0x30u

/* Xilinx AXI DMA Simple Mode (0x43C1_0000) register offsets */
#define DMA_MM2S_DMACR    0x00u
#define DMA_MM2S_DMASR    0x04u
#define DMA_MM2S_SA       0x18u
#define DMA_MM2S_LENGTH   0x28u
#define DMA_S2MM_DMACR    0x30u
#define DMA_S2MM_DMASR    0x34u

#define DMA_CR_RS         (1u << 0)
#define DMA_CR_RESET      (1u << 2)
#define DMA_CR_IOC_IRQEN  (1u << 12)
#define DMA_SR_HALTED     (1u << 0)
#define DMA_SR_IDLE       (1u << 1)
#define DMA_SR_IOC_IRQ    (1u << 12)
#define DMA_SR_ERR_MASK   0x00000770u

#define DMA_IN_OFFSET     0x000000u
#define DMA_MIN_BYTES (BX71_RF_MAX_SAMPLES * sizeof(int32_t))

typedef struct {
    int fd;
    volatile uint32_t *regs;
    size_t map_size;
} uio_dev_t;

typedef struct {
    pthread_mutex_t lock;
    pthread_mutex_t rf_lock;
    uio_dev_t ctrl;
    uio_dev_t feed;
    uio_dev_t dma_cap;
    uio_dev_t rf;
    int dmabuf_fd;
    uint8_t *dmabuf_virt;
    uint32_t dmabuf_phys;
    size_t dmabuf_size;
    char dmabuf_name[64];
    int use_cache_sync;
    volatile uint32_t *ring;
    int ring_active;
    uint64_t consumed, produced;
    bx71_capture_info_t capture;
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

static int open_uio(const char *env_key, uint32_t address, uio_dev_t *out)
{
    out->fd = -1;
    out->regs = NULL;
    out->map_size = address == 0x43c80000u ? 0x40000u : 0x10000u;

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
            snprintf(name_path, sizeof(name_path), "/sys/class/uio/%s/maps/map0/addr", ent->d_name);
            if (read_sysfs_str(name_path, name_val, sizeof(name_val)) == 0 &&
                strtoul(name_val, NULL, 0) == address) {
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

static int reset_feed(linux_hw_t *st)
{
    volatile uint32_t *dma = st->feed.regs;
    reg_wr(dma, DMA_MM2S_DMACR, DMA_CR_RESET);
    uint64_t deadline = monotonic_ms() + 200u;
    while (reg_rd(dma, DMA_MM2S_DMACR) & DMA_CR_RESET) {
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

// Cyclic AXI DMA RX. The Linux image reserves DDR above 480 MiB. Keep
// RX 描述符和双通道数据在同一块预留 DDR 中，描述符环位于数据之前。
static volatile uint32_t *ring_block(linux_hw_t *st, unsigned slot)
{
    return st->ring + (PAIR_SLOTS*BD_BYTES + slot*PAIR_STRIDE)/4;
}

static int stop_stream(linux_hw_t *st)
{
    if (!st->ring_active) return 0;
    reg_wr(st->ctrl.regs, CTRL_CAP_LEN, 0);
    dma_barrier();
    usleep(20);
    st->ring_active = 0;
    return reset_axi_dma_s2mm(st->dma_cap.regs);
}

static int map_ring(bx71_hw_t *hw, linux_hw_t *st)
{
    if (st->ring) return 0;
    unsigned lo, hi;
    char line[200];
    FILE *map = fopen("/proc/iomem","r");
    int reserved = 0;
    if (map) {
        while (fgets(line,sizeof line,map)) {
            if (sscanf(line,"%x-%x",&lo,&hi) != 2) continue;
            if (!lo && hi == 0x1dffffff && strstr(line,"System RAM")) reserved = 1;
            if (lo < RING_PA + RING_SIZE && hi >= RING_PA) { reserved=0; break; }
        }
        fclose(map);
    }
    if (!reserved || (st->dmabuf_phys < RING_PA + RING_SIZE &&
                      st->dmabuf_phys + st->dmabuf_size > RING_PA)) {
        bx71_hw_set_error(hw,"Continuous capture requires BX71 mem=480M and reserved ring DDR");
        return -1;
    }
    int fd = open("/dev/mem",O_RDWR | O_SYNC);
    if (fd < 0) { bx71_hw_set_error(hw,"Cannot open ring memory"); return -1; }
    void *base = mmap(NULL,RING_SIZE,PROT_READ | PROT_WRITE,MAP_SHARED,fd,RING_PA);
    close(fd);
    if (base == MAP_FAILED) { bx71_hw_set_error(hw,"Cannot map ring DDR"); return -1; }
    st->ring = base;
    return 0;
}

static int arm_stream(bx71_hw_t *hw, linux_hw_t *st,int finite)
{
    if (map_ring(hw,st)) return -1;
    volatile uint32_t *dma = st->dma_cap.regs;
    reg_wr(st->ctrl.regs,CTRL_CAP_LEN,0);
    dma_barrier();
    usleep(20);
    if (reset_axi_dma_s2mm(dma) || !(reg_rd(dma,DMA_S2MM_DMASR) & 8)) {
        bx71_hw_set_error(hw,"Missing AXI DMA scatter/gather engine");
        return -1;
    }
    const unsigned slots=finite?128:(PAIR_SLOTS);
    const unsigned stride=PAIR_STRIDE;
    for (unsigned i=0; i<slots; ++i) {
        volatile uint32_t *bd = st->ring+i*(BD_BYTES/4);
        bd[0] = RING_PA + ((i+1)&(slots-1))*BD_BYTES;
        bd[1] = 0;
        bd[2] = RING_PA + (PAIR_SLOTS)*BD_BYTES + i*stride;
        bd[3] = bd[4] = bd[5] = 0;
        bd[6] = PAIR_BYTES;
        bd[7] = 0;
        volatile uint32_t *p=ring_block(st,i);
        p[0]=p[1]=p[514]=p[515]=0;
    }
    const unsigned div = hw->dds_state.sample_div;
    int exponent = 0;
    double fraction = frexp(pow((double)div,8),&exponent);
    unsigned gain = (unsigned)llround(32768.0/fraction) & 65535u;
    unsigned shift = div == 1 ? 0 : (unsigned)(exponent - 2);
    reg_wr(st->ctrl.regs, CTRL_DDS_SAMPLE_DIV, (gain << 16) | div);
    dma_barrier();
    reg_wr(dma,RX_CUR,RING_PA);
    reg_wr(dma,DMA_S2MM_DMACR,CYCLIC | DMA_CR_RS);
    dma_barrier();
    // A tail outside the chain starts cyclic operation without a stop descriptor.
    reg_wr(dma,RX_TAIL,RING_PA + BD_BYTES * slots);
    dma_barrier();
    reg_wr(st->ctrl.regs,CTRL_CAP_LEN,0x8000u | (shift<<8) | (finite?128:0));
    dma_barrier();
    st->ring_active = 1;
    st->consumed = 0;
    st->produced = 0;
    ++st->capture.stream_id;
    st->capture.skipped = 0;
    usleep(20);
    return 0;
}

static int start_stream(bx71_hw_t *hw,linux_hw_t *st) {return arm_stream(hw,st,0);}
static int stream_read_pairs(bx71_hw_t *hw,int32_t *xy,unsigned count,bx71_capture_info_t *info)
{
    linux_hw_t *st=hw->impl;
    volatile uint32_t *dma=st->dma_cap.regs;
    if (!st->ring_active && start_stream(hw,st)) return -1;
    const uint64_t deadline=monotonic_ms()+500+(uint64_t)(count+BLOCK_SAMPLES+64)*1000/hw->dds_state.sample_rate_hz;
    while (monotonic_ms()<deadline) {
        uint32_t status=reg_rd(dma,DMA_S2MM_DMASR);
        if ((status&DMA_SR_ERR_MASK) || !(reg_rd(st->ctrl.regs,CTRL_CAP_CTRL)&1)) {
            bx71_hw_set_error(hw,"Pair stream overflow or DMA fault (status=%08x)",status);
            stop_stream(st);
            return -1;
        }
        unsigned cur=(reg_rd(dma,RX_CUR)-RING_PA)/BD_BYTES;
        st->produced = pair_ring_end(ring_block(st,0), cur, st->produced);
        uint64_t end=st->produced,first=st->consumed;
        if (end<first+count) { usleep(80);continue; }
        uint64_t limit=hw->dds_state.sample_rate_hz/4u;
        if(limit<2*count+256) limit=2*count+256;
        if(limit>PAIR_SLOTS*128) limit=PAIR_SLOTS*128;
        if(end-first>limit) first=end-count;
        unsigned copied=0;
        while(copied<count) {
            uint64_t pos=first+copied,stamp=(pos&~255ULL)+1;
            unsigned off=pos&255,n=256-off;
            if(n>count-copied)n=count-copied;
            volatile uint32_t *p=ring_block(st,(pos>>8)&(PAIR_SLOTS-1));
            uint32_t lo=(uint32_t)stamp,hi=stamp>>32;
            if(p[0]!=lo || p[1]!=hi || p[514]!=lo || p[515]!=hi) break;
            dma_barrier();
            for(unsigned i=0;i<2*n;++i) xy[2*copied+i]=(int32_t)p[2+2*off+i];
            dma_barrier();
            if(p[0]!=lo || p[1]!=hi || p[514]!=lo || p[515]!=hi) break;
            copied+=n;
        }
        if(copied!=count) continue;
        st->capture.first_sample=first;
        st->capture.skipped=first-st->consumed;
        st->capture.produced=end;
        st->consumed=first+count;
        *info=st->capture;
        // 读取监视流启动以来的末级 FIR 饱和次数。寄存器按字节寻址，RTL 按字寻址。
        unsigned d=hw->dds_state.sample_div;
        hw->clip_valid=d==2 || d==12 || d==125 || d==312 || d==625;
        if (hw->clip_valid) {
            hw->clips[0]=reg_rd(st->rf.regs,48*4);
            hw->clips[1]=reg_rd(st->rf.regs,49*4);
        }
        return 0;
    }
    bx71_hw_set_error(hw,"Q31 pair ring timeout: status=%08x current=%08x header=%08x tail=%08x",
        reg_rd(dma,DMA_S2MM_DMASR),reg_rd(dma,RX_CUR),ring_block(st,0)[0],ring_block(st,0)[514]);
    stop_stream(st);
    return -1;
}

static int linux_io_capture(bx71_hw_t *hw,int32_t *xy,unsigned n,bx71_capture_info_t *info)
{
    linux_hw_t *st=hw->impl;
    pthread_mutex_lock(&st->lock);
    int rc=stream_read_pairs(hw,xy,n,info);
    pthread_mutex_unlock(&st->lock);
    return rc;
}

static int linux_io_set(bx71_hw_t *hw,const bx71_io_t *cfg,unsigned sync)
{
    linux_hw_t *st=hw->impl;
    uint32_t words[12]={0};
    for(int ch=0;ch<2;++ch) {
        const bx71_output_t *o=cfg->out+ch;
        const double clock = BX71_RF_SAMPLE_RATE_HZ;
        uint64_t step=(uint64_t)llround(ldexp(o->hz/clock,64));
        uint32_t *w=words+6*ch;
        w[0]=step;w[1]=step>>32;
        w[2]=(uint32_t)llround(o->gain*2147483648.);
        w[3]=(uint32_t)(int32_t)llround(fmin(2147483647.,o->offset*2147483648.));
        w[4]=(uint32_t)llround(o->phase_deg*(4294967296./360.));
        // 第六字 bit 4 对应 cfg[164]。bit 3 仍由 OUT1 的转换器选路占用。
        // 一次提交同时屏蔽激励和抖动，避免先后写两个开关产生中间帧。
        w[5]=o->wave | (o->muted ? 0u : ((o->enabled<<2) | (o->dither<<4)));
    }
    words[5]|=cfg->external<<3;
    pthread_mutex_lock(&st->lock);
    int rc=-1;
    if (stop_stream(st)) goto done;
    volatile uint32_t *ctrl=st->ctrl.regs;
    uint64_t deadline=monotonic_ms()+100;
    reg_wr(ctrl,CTRL_CAP_CTRL,1); // clear previous commit acknowledgement
    dma_barrier();
    for(unsigned i=0;i<=24;++i) {
        unsigned val=i==24 ? 0xff0000|sync : (i<<16)|((words[i/2]>>(16*(i&1)))&65535);
        reg_wr(ctrl,CTRL_CONFIG_WORD,0xa5000000|val);
        dma_barrier();
        while (reg_rd(ctrl,CTRL_CAP_CTRL)&4) if(monotonic_ms()>=deadline) goto done;
    }
    while(!(reg_rd(ctrl,CTRL_CAP_CTRL)&2)) if(monotonic_ms()>=deadline) goto done;
    rc=0;
done:
    pthread_mutex_unlock(&st->lock);
    if(rc) bx71_hw_set_error(hw,"Duplex configuration not acknowledged");
    return rc;
}
static void linux_close(bx71_hw_t *hw)
{
    linux_hw_t *st = (linux_hw_t *)hw->impl;
    if (!st) return;
    stop_stream(st);
    if (st->ring) munmap((void *)st->ring,RING_SIZE);
    if (st->dmabuf_virt) munmap(st->dmabuf_virt, st->dmabuf_size);
    if (st->dmabuf_fd >= 0) close(st->dmabuf_fd);
    close_uio(&st->rf);
    close_uio(&st->dma_cap);
    close_uio(&st->feed);
    close_uio(&st->ctrl);
    pthread_mutex_destroy(&st->lock);
    pthread_mutex_destroy(&st->rf_lock);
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
    pthread_mutex_unlock(&st->lock);
    return 0;
}

static double read_signed96(volatile uint32_t *reg,unsigned off,int frac)
{
    uint32_t a=reg_rd(reg,off),b=reg_rd(reg,off+4),c=reg_rd(reg,off+8);
    int neg=c>>31;
    if(neg){a=~a;b=~b;c=~c;}
    double val=ldexp((double)c,64)+ldexp((double)b,32)+(double)a+neg;
    return ldexp(neg?-val:val,-frac);
}

static double integral96(volatile uint32_t *reg,unsigned index,int frac)
{
    return read_signed96(reg,64+12*index,frac);
}

// 一个分界八个字。两个 Q62 乘积和都按 96 位读回，Q31 原码和占最后 64 位。
static void read_windows(volatile uint32_t *reg,bx71_tone_windows_t *w)
{
    for (int ch=0;ch<2;ch++) for (int k=0;k<2;k++) {
        unsigned off=32*(2*ch+k);
        w->i[ch][k]=read_signed96(reg,off,62);
        w->q[ch][k]=read_signed96(reg,off+12,62);
        int64_t sum=(int64_t)(int32_t)reg_rd(reg,off+28)*INT64_C(4294967296)+reg_rd(reg,off+24);
        w->sum[ch][k]=ldexp((double)sum,-31);
    }
}

static int load_awg(bx71_hw_t *hw,linux_hw_t *st,const bx71_sequence_t *s)
{
    volatile uint32_t *reg=st->rf.regs,*dma=st->feed.regs;
    if (!dma) {
        bx71_hw_set_error(hw,"AWG DMA is not mapped");
        return -1;
    }
    unsigned size=s->count*((s->mode&BX71_SEQ_STEREO)?8:4);
    unsigned bytes=(size+7u)&~7u;
    uint8_t *buf=st->dmabuf_virt+DMA_IN_OFFSET;
    memcpy(buf,s->wave,size);
    if(bytes>size) memset(buf+size,0,bytes-size);
    dmabuf_sync_to_device(st,DMA_IN_OFFSET,bytes);
    reg_wr(reg,4,4);
    dma_barrier();
    reg_wr(dma,DMA_MM2S_DMASR,DMA_SR_IOC_IRQ|DMA_SR_ERR_MASK);
    reg_wr(dma,DMA_MM2S_DMACR,DMA_CR_RS|DMA_CR_IOC_IRQEN);
    reg_wr(dma,DMA_MM2S_SA,st->dmabuf_phys+DMA_IN_OFFSET);
    dma_barrier();
    reg_wr(dma,DMA_MM2S_LENGTH,bytes);
    uint64_t deadline=monotonic_ms()+250;
    while(monotonic_ms()<deadline) {
        uint32_t status=reg_rd(dma,DMA_MM2S_DMASR);
        if(status&DMA_SR_ERR_MASK) break;
        if((status&DMA_SR_IDLE) && !(reg_rd(reg,16)&16) && reg_rd(reg,20)==bytes/8) return 0;
    }
    bx71_hw_set_error(hw,"AWG preload failed: dma=%08x words=%u",reg_rd(dma,DMA_MM2S_DMASR),reg_rd(reg,20));
    reset_feed(st);return -1;
}

static int run_sequence(bx71_hw_t *hw,const bx71_sequence_t *s,int32_t *xy,bx71_integrals_t *m,bx71_tone_windows_t *w)
{
    linux_hw_t *st=hw->impl;
    volatile uint32_t *r=st->rf.regs;
    if(!(st->caps_flags&BX71_CAP_FABRIC) || !r) return -1;
    pthread_mutex_lock(&st->lock);
    int rc=-1;
    reg_wr(r,4,2);
    if(stop_stream(st)) {bx71_hw_set_error(hw,"Cannot stop monitor");goto cleanup;}
    if (!(s->mode & (BX71_RF_PRBS | BX71_SEQ_TONE | BX71_SEQ_LIVE)) && load_awg(hw,st,s)) goto cleanup;
    uint64_t step=(uint64_t)llround(ldexp(s->frequency_hz / BX71_RF_SAMPLE_RATE_HZ,64));
    reg_wr(r,8,s->count);reg_wr(r,12,s->mode | (w ? 2048u : 0));reg_wr(r,20,1);reg_wr(r,24,s->divisor);
    reg_wr(r,28,(uint32_t)step);reg_wr(r,32,(uint32_t)(step>>32));
    reg_wr(r,36,(uint32_t)llround(s->gain*2147483648.));reg_wr(r,40,s->settle_ticks);
    if (w) {
        // 此任务没有原始数据包。保持有限记录时钟，绕开描述符、DMA 复位和 PCM 回读。
        for (int ch=0;ch<2;ch++) reg_wr(r,184+4*ch,w->cut[ch][0]|(w->cut[ch][1]<<16));
        reg_wr(st->ctrl.regs,CTRL_CAP_LEN,0x8080u);
        dma_barrier();
        usleep(3); /* 前端复位释放需 127 个 100 MHz 周期 */
    } else if(arm_stream(hw,st,1)) goto cleanup;
    dma_barrier();
    reg_wr(r,4,1);
    dma_barrier();
    uint64_t span=(uint64_t)s->count*s->divisor+s->settle_ticks;
    uint64_t deadline=monotonic_ms()+500+span/100000+((s->mode & BX71_SEQ_RISING)?2000:0);
    unsigned final=(s->count-1)/256;
    volatile uint32_t *last=w ? NULL : ring_block(st,final);
    for(;;) {
        uint32_t status=reg_rd(r,16),dma=w ? 0 : reg_rd(st->dma_cap.regs,DMA_S2MM_DMASR);
        if(hw->rf_cancelled && hw->rf_cancelled(hw->rf_cancel_context)) {
            bx71_hw_set_error(hw,"Measurement cancelled");goto cleanup;
        }
        if((status&12) || (dma&DMA_SR_ERR_MASK) || !(reg_rd(st->ctrl.regs,CTRL_CAP_CTRL)&1) ||
           monotonic_ms()>=deadline) {
            bx71_hw_set_error(hw,"Record fault/timeout seq=%08x dma=%08x n=%u tail=%u",status,dma,reg_rd(r,44),w ? 0 : last[514]);goto cleanup;
        }
        if((status&2) && (w || (last[514]==final*256+1 && last[515]==0))) break;
        if(span>200000 || (s->mode & BX71_SEQ_RISING)) usleep(250);
    }
    dma_barrier();
    if (w) read_windows(r+64,w);
    else for(unsigned i=0;i<=final;++i) {
        volatile uint32_t *p=ring_block(st,i);
        unsigned n=s->count-i*256;
        if(n>256)n=256;
        if(p[0]!=i*256+1 || p[1] || p[514]!=p[0] || p[515]) {
            bx71_hw_set_error(hw,"Non-contiguous pair record at block %u",i);goto cleanup;
        }
        for(unsigned j=0;j<n*2;j++) xy[i*512+j]=(int32_t)p[j+2];
    }
        m->first_i=ldexp((int32_t)reg_rd(r,176),-31);
        m->first_q=ldexp((int32_t)reg_rd(r,180),-31);
    m->first_tick=((uint64_t)reg_rd(r,52)<<32)|reg_rd(r,48);
    m->last_tick=((uint64_t)reg_rd(r,60)<<32)|reg_rd(r,56);
    if(reg_rd(r,44)!=s->count || m->last_tick-m->first_tick!=(uint64_t)(s->count-1)*s->divisor) {
        bx71_hw_set_error(hw,"Pair count or timebase mismatch");goto cleanup;
    }
    for(unsigned k=0;k<2;k++) {
        m->power[k]=integral96(r,k,62);
        m->i[k]=integral96(r,2+2*k,62);m->q[k]=integral96(r,3+2*k,62);
        m->sum[k]=integral96(r,6+k,31);
        m->minimum[k]=ldexp((int32_t)reg_rd(r,160+8*k),-31);
        m->maximum[k]=ldexp((int32_t)reg_rd(r,164+8*k),-31);
    }
    rc=0;
cleanup:
    reg_wr(r,4,2);dma_barrier();
    if(w) {reg_wr(st->ctrl.regs,CTRL_CAP_LEN,0);dma_barrier();}
    else if(stop_stream(st) && !rc) {bx71_hw_set_error(hw,"Record release timeout");rc=-1;}
    pthread_mutex_unlock(&st->lock);
    return rc;
}
// 配置一批同频段的自主扫频，先写步长表，最后用点数原子提交。
// 轮询只负责完成/超时/取消，采样和频点切换完全由 100 MHz 域控制。
static int linux_tone_plan(bx71_hw_t *hw,const bx71_sequence_t *s,const double *hz,uint32_t n,
                           const bx71_tone_windows_t *w,bx71_tone_result_t *out)
{
    linux_hw_t *st=hw->impl;
    volatile uint32_t *r=st->rf.regs;
    if (!r || !(st->caps_flags & BX71_CAP_TONE_PLAN)) return -1;
    pthread_mutex_lock(&st->lock);
    int rc=-1;
    reg_wr(r,4,2);
    if (stop_stream(st)) {bx71_hw_set_error(hw,"Cannot stop monitor");goto release;}
    reg_wr(r,8,s->count);reg_wr(r,12,s->mode|2048u);reg_wr(r,24,s->divisor);
    reg_wr(r,36,(uint32_t)llround(s->gain*2147483648.));reg_wr(r,40,s->settle_ticks);
    for (unsigned c=0;c<2;c++) reg_wr(r,184+4*c,w->cut[c][0]|(w->cut[c][1]<<16));
    reg_wr(st->ctrl.regs,CTRL_CAP_LEN,0x8080u);dma_barrier();
    for(uint32_t j=0;j<n;j++) {
        uint64_t step=(uint64_t)llround(ldexp(hz[j]/BX71_RF_SAMPLE_RATE_HZ,64));
        reg_wr(r,512+8*j,(uint32_t)step);reg_wr(r,516+8*j,(uint32_t)(step>>32));
    }
    dma_barrier();usleep(3);reg_wr(r,768,n);dma_barrier();
    uint64_t span=(uint64_t)s->count*s->divisor+s->settle_ticks+128;
    uint64_t deadline=monotonic_ms()+500+n*span/100000;
    for(;;) {
        uint32_t status=reg_rd(r,768);
        if(hw->rf_cancelled && hw->rf_cancelled(hw->rf_cancel_context)) {
            bx71_hw_set_error(hw,"Measurement cancelled");goto release;
        }
        if(status==(1024u|n)) break;
        if((status&512u) || monotonic_ms()>=deadline) {
            bx71_hw_set_error(hw,"Tone plan failed: status=%08x requested=%u",status,n);goto release;
        }
        if(span*n>200000)usleep(100);
    }
    dma_barrier();
    for(uint32_t j=0;j<n;j++) {
        volatile uint32_t *p=r+1024+64*j;
        bx71_integrals_t *m=&out[j].total;
        for(unsigned ch=0;ch<2;ch++) {
            m->power[ch]=read_signed96(p,12*ch,62);
            m->i[ch]=read_signed96(p,24+24*ch,62);
            m->q[ch]=read_signed96(p,36+24*ch,62);
            m->sum[ch]=read_signed96(p,72+12*ch,31);
        }
        m->first_tick=((uint64_t)reg_rd(p,100)<<32)|reg_rd(p,96);
        m->last_tick=((uint64_t)reg_rd(p,108)<<32)|reg_rd(p,104);
        m->first_i=ldexp((int32_t)reg_rd(p,112),-31);
        m->first_q=ldexp((int32_t)reg_rd(p,116),-31);
        if(reg_rd(p,124)!=s->count || m->last_tick-m->first_tick!=(uint64_t)(s->count-1)*s->divisor ||
           (j && m->first_tick<=out[j-1].total.last_tick)) {
            bx71_hw_set_error(hw,"Invalid tone plan timebase at point %u",j);goto release;
        }
        out[j].windows=*w;
        read_windows(p+32,&out[j].windows);
    }
    rc=0;
release:
    reg_wr(r,4,2);dma_barrier();reg_wr(st->ctrl.regs,CTRL_CAP_LEN,0);dma_barrier();
    pthread_mutex_unlock(&st->lock);
    return rc;
}
static int linux_sequence(bx71_hw_t *hw,const bx71_sequence_t *s,int32_t *xy,bx71_integrals_t *m)
{
    return run_sequence(hw,s,xy,m,NULL);
}
static int linux_windows(bx71_hw_t *hw,const bx71_sequence_t *s,bx71_integrals_t *m,bx71_tone_windows_t *w)
{
    linux_hw_t *st=hw->impl;
    if (!(st->caps_flags & BX71_CAP_TONE_WINDOWS)) return -1;
    return run_sequence(hw,s,NULL,m,w);
}


static const bx71_hw_ops_t k_linux_ops = {
    .close=linux_close, .get_caps=linux_get_caps, .io_set=linux_io_set,
    .io_capture=linux_io_capture, .sequence=linux_sequence,
    .tone_windows=linux_windows, .tone_plan=linux_tone_plan
};

int bx71_hw_linux_init(bx71_hw_t *hw)
{
    linux_hw_t *st = (linux_hw_t *)calloc(1, sizeof(linux_hw_t));
    if (!st) return -1;
    st->ctrl.fd = st->feed.fd = st->dma_cap.fd = st->rf.fd = st->dmabuf_fd = -1;
    pthread_mutex_init(&st->lock, NULL);
    pthread_mutex_init(&st->rf_lock, NULL);
    hw->impl = st;
    if (open_uio("BX71_UIO_CTRL", 0x43c40000, &st->ctrl) || reg_rd(st->ctrl.regs, CTRL_MAGIC) != BX71_PL_MAGIC) {
        bx71_hw_set_error(hw,"Missing BX71 controller");
        linux_close(hw);
        return -1;
    }
    st->pl_version=reg_rd(st->ctrl.regs, CTRL_VERSION);
    st->caps_flags=reg_rd(st->ctrl.regs, CTRL_CAPS);
    if (st->pl_version != BX71_PL_VERSION ||
        (st->caps_flags & ~BX71_CAP_CONVERTER_IO) != BX71_PL_CAPS) {
        bx71_hw_set_error(hw,"Unexpected PL version or capabilities: %08x / %08x",st->pl_version,st->caps_flags);
        linux_close(hw);
        return -1;
    }
    if (open_uio("BX71_UIO_DMA_AWG", 0x43c10000, &st->feed) ||
        open_uio("BX71_UIO_DMA_CAP", 0x43c50000, &st->dma_cap) ||
        open_uio("BX71_UIO_RF", 0x43c80000, &st->rf) ||
        st->rf.map_size < 0x30000u || reg_rd(st->rf.regs,0)!=0x42585246u ||
        flock(st->dma_cap.fd,LOCK_EX | LOCK_NB)!=0) {
        bx71_hw_set_error(hw,"Missing or busy BX71 measurement interface");
        linux_close(hw);
        return -1;
    }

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
                              st->dmabuf_name, st->dmabuf_size, (unsigned)DMA_MIN_BYTES);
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

    if (reset_feed(st) != 0) {
        bx71_hw_set_error(hw, "Failed to reset waveform DMA");
        hw->impl = st;
        linux_close(hw);
        return -1;
    }
    {
        reg_wr(st->ctrl.regs,CTRL_CAP_LEN,0);
        dma_barrier();
        usleep(20);
    }
    if (reset_axi_dma_s2mm(st->dma_cap.regs) != 0) {
        bx71_hw_set_error(hw, "Failed to reset axi_dma_cap");
        hw->impl = st;
        linux_close(hw);
        return -1;
    }

    hw->ops  = &k_linux_ops;
    hw->impl = st;
    return 0;
}
#endif /* __linux__ */
