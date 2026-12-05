#ifndef BX71_HW_INTERNAL_H
#define BX71_HW_INTERNAL_H

#include "bx71_hw.h"
#include <stddef.h>

typedef struct bx71_hw_ops {
    int (*get_caps)(bx71_hw_t *, bx71_hw_caps_t *);
    void (*close)(bx71_hw_t *hw);
    int (*io_set)(bx71_hw_t *, const bx71_io_t *, unsigned);
    int (*io_capture)(bx71_hw_t *, int32_t *, unsigned, bx71_capture_info_t *);
    int (*sequence)(bx71_hw_t *,const bx71_sequence_t *,int32_t *,bx71_integrals_t *);
    int (*tone_windows)(bx71_hw_t *,const bx71_sequence_t *,bx71_integrals_t *,bx71_tone_windows_t *);
    int (*tone_plan)(bx71_hw_t *,const bx71_sequence_t *,const double *,uint32_t,
                     const bx71_tone_windows_t *,bx71_tone_result_t *);
} bx71_hw_ops_t;

typedef struct {
    uint32_t num_sections;
    double   gain;
    bx71_biquad_section_t secs[BX71_HW_BIQUAD_MAX_SECTIONS];
    double   z1[BX71_HW_BIQUAD_MAX_SECTIONS];
    double   z2[BX71_HW_BIQUAD_MAX_SECTIONS];
} bx71_filter_slot_t;

struct bx71_hw {
    const bx71_hw_ops_t *ops;
    void *impl;
    bx71_dds_state_t dds_state;
    bx71_io_t io;
    bx71_filter_slot_t biquad[BX71_HW_BIQUAD_MAX_SLOTS];
    int (*rf_cancelled)(void *);
    void *rf_cancel_context;
    uint32_t clips[2];
    int clip_valid;
    char error[256];
#ifdef BX71_TEST_COUNTS
    unsigned preview_calls[2];
#endif
};

void bx71_hw_set_error(bx71_hw_t *hw, const char *fmt, ...);

int bx71_hw_sim_init(bx71_hw_t *hw);
int bx71_hw_linux_init(bx71_hw_t *hw);

#endif /* BX71_HW_INTERNAL_H */
