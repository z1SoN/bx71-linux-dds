#ifndef SWEEP_PRODUCT_H
#define SWEEP_PRODUCT_H

constexpr unsigned kMaxSweepRows = 32768;

struct SweepInput {
    double y_re;
    double y_im;
    double inv_re;
    double inv_im;
};

struct SweepOutput {
    double h_re;
    double h_im;
};

static_assert(sizeof(SweepInput) == 32, "Input DDR stride");
static_assert(sizeof(SweepOutput) == 16, "Output DDR stride");

void sweep_product(const SweepInput *in, SweepOutput *out, unsigned count);

#endif
