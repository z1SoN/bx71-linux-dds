// LVGL Test HAL for the BX71 V3 J3 bitstream and the 480 MiB Linux layout.
#include "hal.h"
#include "bx71_hw.h"
#include "touch.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

enum { WIDTH = 800, HEIGHT = 480, STRIDE = WIDTH * 3, FRAME = HEIGHT * STRIDE,
       FRAME_PA = 0x1e400000, VDMA = 0x43c20000, VTC = 0x43c30000, CTRL = 0x43c40000 };

static uint32_t canvas[FRAME / 4];
static volatile uint32_t *scanout;
static volatile uint32_t *dma;
static volatile uint32_t *ctrl;

static uint32_t ticks(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000);
}

static void flush(lv_display_t *display, const lv_area_t *area, uint8_t *pixels)
{
    // DIRECT mode supplies the full canvas. Use aligned stores to ARM device memory.
    const uint32_t *src = (const uint32_t *)pixels;
    for (int y = area->y1; y <= area->y2; ++y) {
        int first = (y * STRIDE + area->x1 * 3) / 4;
        int end = (y * STRIDE + (area->x2 + 1) * 3 + 3) / 4;
        for (int i = first; i < end; ++i) scanout[i] = src[i];
    }
    __sync_synchronize();
    if (lv_display_flush_is_last(display) && ctrl[0x14 / 4] && !getenv("BX71_BARS"))
        ctrl[0x14 / 4] = 0;
    lv_display_flush_ready(display);
}

static int reserved(void)
{
    FILE *map = fopen("/proc/iomem", "r");
    if (!map) return 0;
    char line[256];
    unsigned low, high;
    int found = 0;
    while (fgets(line, sizeof line, map)) {
        if (sscanf(line, "%x-%x", &low, &high) != 2) continue;
        if (strstr(line, "System RAM") && low == 0 && high == 0x1dffffff) found = 1;
        if (low < FRAME_PA + FRAME && high >= FRAME_PA) {
            found = 0;
            break;
        }
    }
    fclose(map);
    return found;
}

static void stop_panel(void)
{
    ctrl[0x14 / 4] = 1;
    dma[0] = 0;
}

lv_display_t *hal_init(int32_t width, int32_t height)
{
    if (width != WIDTH || height != HEIGHT || !reserved()) {
        fprintf(stderr, "J3 needs 800x480 and the BX71 mem=480M reserved DDR layout\n");
        return NULL;
    }
    if (!access("/sys/bus/platform/devices/43c20000.dma/driver", F_OK) ||
        !access("/sys/bus/platform/devices/43c30000.v_tc/driver", F_OK)) {
        fprintf(stderr, "Release the Linux VDMA and VTC drivers before opening J3\n");
        return NULL;
    }
    int fd = open("/dev/mem", O_RDWR | O_SYNC);
    if (fd < 0) { perror("/dev/mem"); return NULL; }
    ctrl = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, CTRL);
    dma = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, VDMA);
    volatile uint32_t *vtc = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, VTC);
    scanout = mmap(NULL, FRAME, PROT_READ | PROT_WRITE, MAP_SHARED, fd, FRAME_PA);
    close(fd);
    if (ctrl == MAP_FAILED || dma == MAP_FAILED || vtc == MAP_FAILED || scanout == MAP_FAILED) {
        perror("J3 mmap");
        return NULL;
    }
    if (ctrl[0] != 0x42583732 || !(ctrl[2] & BX71_CAP_J3_RGB565)) {
        fprintf(stderr, "J3 bitstream required, caps=%08x\n", ctrl[2]);
        return NULL;
    }

    dma[0] = 4; // MM2S reset
    for (int i = 0; i < 100 && (dma[0] & 4); ++i) usleep(1000);
    if (dma[0] & 4) { fprintf(stderr, "VDMA reset timeout\n"); return NULL; }
    atexit(stop_panel);
    ctrl[0x14 / 4] = 1;
    for (int i = 0; i < FRAME / 4; ++i) scanout[i] = 0;
    __sync_synchronize();
    // Custom VTC presets can retain the 720p VBLANK horizontal offset (1390).
    // Select generator registers and move both edges inside our 1056-clock line.
    vtc[0] = 0x03fdef00;
    vtc[0x7c / 4] = (WIDTH << 16) | WIDTH;
    vtc[0] = 0x03fdef07;
    dma[0] = 3; // Run, circular mode, all three slots point at the same canvas.
    for (int slot = 0; slot < 3; ++slot) dma[0x5c / 4 + slot] = FRAME_PA;
    dma[0x58 / 4] = STRIDE;
    dma[0x54 / 4] = STRIDE;
    dma[0x50 / 4] = HEIGHT; // VSIZE commits the transfer.
    for (int i = 0; i < 200 && !(ctrl[6] & 1); ++i) usleep(10000);
    fprintf(stderr, "J3 800x480 lock=%u VDMA=%08x VTC=%08x\n", ctrl[6] & 1, dma[1], vtc[0]);
    if (!(ctrl[6] & 1) || (dma[1] & 0x7f1)) return NULL;

    lv_display_t *display = lv_display_create(WIDTH, HEIGHT);
    if (!display) return NULL;
    lv_tick_set_cb(ticks);
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB888);
    lv_display_set_buffers(display, canvas, NULL, FRAME, LV_DISPLAY_RENDER_MODE_DIRECT);
    lv_display_set_flush_cb(display, flush);
    const char *input = getenv("LVGL_EVDEV");
    if (input && *input) {
        if (!lv_evdev_create(LV_INDEV_TYPE_POINTER, input))
            fprintf(stderr, "Cannot open LVGL_EVDEV %s\n", input);
    } else {
        j3_touch_init(display, ctrl);
    }
    return display;
}
