#ifndef BX71_HW_INTERNAL_H
#define BX71_HW_INTERNAL_H

#include "bx71_hw.h"
#include <stddef.h>

typedef struct bx71_hw_ops {
    void (*close)(bx71_hw_t *hw);
    int  (*get_caps)(bx71_hw_t *hw, bx71_hw_caps_t *out);
    int  (*sweep_product)(bx71_hw_t *hw, const double *input, double *output, uint32_t count);
    int  (*fft_f32)(bx71_hw_t *hw, const float *in_re_im, float *out_re_im, uint32_t n, int inverse);
    int  (*hdmi_set_test_pattern)(bx71_hw_t *hw, int enable);
    int  (*dds_apply)(bx71_hw_t *hw, const bx71_dds_state_t *state);
    int  (*dds_capture_i16)(bx71_hw_t *hw, int16_t *out_samples, uint32_t count);
} bx71_hw_ops_t;

struct bx71_hw {
    const bx71_hw_ops_t *ops;
    void *impl;
    bx71_dds_state_t dds_state;
    char error[256];
};

void bx71_hw_set_error(bx71_hw_t *hw, const char *fmt, ...);

int bx71_hw_sim_init(bx71_hw_t *hw);
int bx71_hw_linux_init(bx71_hw_t *hw);

#endif /* BX71_HW_INTERNAL_H */
