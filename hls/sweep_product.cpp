#include "sweep_product.h"

void sweep_product(const SweepInput *in, SweepOutput *out, unsigned count)
{
#pragma HLS INTERFACE mode=m_axi port=in offset=slave bundle=ddr depth=32768
#pragma HLS INTERFACE mode=m_axi port=out offset=slave bundle=ddr depth=32768
#pragma HLS INTERFACE mode=s_axilite port=in bundle=control offset=0x10
#pragma HLS INTERFACE mode=s_axilite port=out bundle=control offset=0x1c
#pragma HLS INTERFACE mode=s_axilite port=count bundle=control offset=0x28
#pragma HLS INTERFACE mode=s_axilite port=return bundle=control

    if (count > kMaxSweepRows) {
        return;
    }

    sweep_bins:
    for (unsigned i = 0; i < count; ++i) {
#pragma HLS LOOP_TRIPCOUNT min=0 max=32768
#pragma HLS PIPELINE
        const SweepInput bin = in[i];
        const SweepOutput product = {
            bin.y_re * bin.inv_re - bin.y_im * bin.inv_im,
            bin.y_re * bin.inv_im + bin.y_im * bin.inv_re,
        };
        out[i] = product;
    }
}
