// J3 open-drain bus on the BX71 PL control register at offset 0x34.
#include "touch.h"
#include "bx71_hw.h"
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

enum { SCL = 1, SDA = 2, INT_RELEASE = 4, RESET_N = 8, IDLE = 15 };
static volatile uint32_t *pins;
static uint8_t address;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void drive(unsigned lines)
{
    *pins = RESET_N | INT_RELEASE | lines;
    uint64_t end = now_ns() + 3500;
    while (now_ns() < end) {}
}

static bool clock_high(unsigned data)
{
    drive(data | SCL);
    if (*pins & SCL) return true;
    uint64_t end = now_ns() + 1000000;
    while (!(*pins & SCL)) {
        if (now_ns() >= end) return false;
    }
    drive(data | SCL);
    return true;
}

static void stop_bus(void)
{
    drive(0);
    clock_high(0);
    drive(SCL | SDA);
}

static bool exchange_bit(bool release, unsigned *sample)
{
    unsigned data = release ? SDA : 0;
    drive(data);
    if (!clock_high(data)) return false;
    if (sample) *sample = (*pins & SDA) != 0;
    drive(data);
    return true;
}

static bool send_byte(uint8_t byte)
{
    for (int bit = 7; bit >= 0; --bit) {
        if (!exchange_bit(byte & (1u << bit), NULL)) return false;
    }
    unsigned nack;
    return exchange_bit(true, &nack) && !nack;
}

static bool start_bus(bool read)
{
    drive(SDA);
    if (!clock_high(SDA) || !(*pins & SDA)) return false;
    drive(SCL);
    drive(0);
    return send_byte((address << 1) | read);
}

static bool select_reg(uint16_t reg)
{
    if (!start_bus(false)) return false;
    if (!send_byte(reg >> 8)) return false;
    return send_byte(reg & 0xff);
}

static bool read_reg(uint16_t reg, uint8_t *buf, unsigned length)
{
    bool ok = select_reg(reg) && start_bus(true);
    for (unsigned i = 0; ok && i < length; ++i) {
        uint8_t byte = 0;
        for (int bit = 0; bit < 8; ++bit) {
            unsigned value;
            ok = exchange_bit(true, &value);
            if (!ok) break;
            byte = (byte << 1) | value;
        }
        if (ok) ok = exchange_bit(i + 1 == length, NULL);
        buf[i] = byte;
    }
    stop_bus();
    return ok;
}

static bool write_reg(uint16_t reg, uint8_t value)
{
    bool ok = select_reg(reg) && send_byte(value);
    stop_bus();
    return ok;
}

static void reset_touch(void)
{
    // Keep INT low across the rising edge of RESET_N to select address 0x5d.
    *pins = SCL | SDA | INT_RELEASE;
    usleep(20000);
    *pins = SCL | SDA;
    usleep(2000);
    *pins = SCL | SDA | RESET_N;
    usleep(60000);
    *pins = IDLE;
    usleep(100000);
}

enum { MAX_CONTACTS = 10, ID_COUNT = 16, CONTACT_BYTES = 8, REPORT_TIMEOUT_MS = 180 };
typedef struct {
    lv_indev_t *device;
    lv_point_t point;
    unsigned id;
    bool pressed;
} TouchSlot;

static TouchSlot slots[MAX_CONTACTS];
static unsigned slot_count;
static bool trace_enabled;
static uint32_t last_report;
static unsigned x_range, y_range;

static unsigned little16(const uint8_t *bytes)
{
    return bytes[0] | ((unsigned)bytes[1] << 8);
}

static bool identify(void)
{
    uint8_t id[6], config[5];
    reset_touch();
    address = 0x5d;
    if (!read_reg(0x8140, id, sizeof id)) {
        address = 0x14;
        if (!read_reg(0x8140, id, sizeof id)) return false;
    }
    if (id[0] < '0' || id[0] > '9' || !read_reg(0x8048, config, sizeof config))
        return false;
    x_range = little16(config);
    y_range = little16(config + 2);
    slot_count = config[4] & 0x0f; // 0x804c, current controller configuration
    fprintf(stderr, "J3 Goodix %.4s address=0x%02x range=%ux%u contacts=%u\n",
            (char *)id, address, x_range, y_range, slot_count);
    return x_range > 1 && y_range > 1 && x_range <= 4096 && y_range <= 4096 &&
           slot_count > 0 && slot_count <= MAX_CONTACTS;
}

static void touch_read(lv_indev_t *device, lv_indev_data_t *data)
{
    const TouchSlot *slot = lv_indev_get_driver_data(device);
    data->point = slot->point;
    data->state = slot->pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void dispatch(TouchSlot *slot, bool pressed)
{
    const bool changed = slot->pressed != pressed;
    slot->pressed = pressed;
    lv_indev_read(slot->device);
    if (trace_enabled && changed)
        fprintf(stderr, "J3 touch id=%u slot=%u %s (%d,%d) lvgl=%d\n",
                slot->id, (unsigned)(slot - slots), pressed ? "down" : "up",
                slot->point.x, slot->point.y, (int)lv_indev_get_state(slot->device));
}

// Goodix can reorder the contacts in every frame. Validate the whole report
// before releasing any pointer, then retain the same LVGL device for each ID.
static bool apply_report(const uint8_t *records, unsigned count)
{
    if (count > slot_count) return false;
    lv_point_t points[ID_COUNT];
    unsigned present = 0;
    for (unsigned i = 0; i < count; ++i) {
        const uint8_t *record = records + CONTACT_BYTES * i;
        const unsigned id = record[0] & 0x0f;
        const unsigned x = little16(record + 1);
        const unsigned y = little16(record + 3);
        if ((present & (1u << id)) || x >= x_range || y >= y_range) return false;
        present |= 1u << id;
        points[id].x = x * 800 / x_range;
        points[id].y = y * 480 / y_range;
    }
    for (unsigned i = 0; i < slot_count; ++i) {
        TouchSlot *slot = &slots[i];
        if (slot->pressed && !(present & (1u << slot->id))) dispatch(slot, false);
    }
    for (unsigned i = 0; i < count; ++i) {
        const unsigned id = records[CONTACT_BYTES * i] & 0x0f;
        TouchSlot *slot = NULL;
        for (unsigned j = 0; j < slot_count; ++j) {
            if (slots[j].pressed && slots[j].id == id) {
                slot = &slots[j];
                break;
            }
            if (!slots[j].pressed && !slot) slot = &slots[j];
        }
        if (!slot) return false;
        slot->id = id;
        slot->point = points[id];
        dispatch(slot, true);
    }
    return true;
}

static void poll_touch(lv_timer_t *timer)
{
    (void)timer;
    uint8_t status;
    if (read_reg(0x814e, &status, 1) && (status & 0x80)) {
        const unsigned count = status & 0x0f;
        uint8_t records[CONTACT_BYTES * MAX_CONTACTS];
        // A failed transfer leaves the frame ready for the next poll.
        if (count > slot_count || !count || read_reg(0x814f, records, count * CONTACT_BYTES)) {
            if (write_reg(0x814e, 0) && apply_report(records, count))
                last_report = lv_tick_get();
        }
    }
    if (lv_tick_elaps(last_report) > REPORT_TIMEOUT_MS)
        apply_report(NULL, 0);
}

void j3_touch_init(lv_display_t *display, volatile uint32_t *ctrl)
{
    if (!(ctrl[2] & BX71_CAP_J3_TOUCH)) return;
    pins = ctrl + 0x34 / 4;
    if (!identify()) {
        fprintf(stderr, "J3 touch controller unavailable, lines=%x\n", *pins);
        return;
    }
    trace_enabled = getenv("BX71_TOUCH_TRACE") != NULL;
    for (unsigned i = 0; i < slot_count; ++i) {
        lv_indev_t *device = lv_indev_create();
        if (!device) {
            slot_count = i;
            break;
        }
        slots[i].device = device;
        lv_indev_set_type(device, LV_INDEV_TYPE_POINTER);
        lv_indev_set_display(device, display);
        lv_indev_set_driver_data(device, &slots[i]);
        lv_indev_set_read_cb(device, touch_read);
        lv_indev_set_mode(device, LV_INDEV_MODE_EVENT);
    }
    if (!slot_count || !lv_timer_create(poll_touch, 12, NULL)) {
        for (unsigned i = 0; i < slot_count; ++i) lv_indev_delete(slots[i].device);
        fprintf(stderr, "J3 touch input allocation failed\n");
    }
}
