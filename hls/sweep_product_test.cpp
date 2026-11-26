#include "sweep_product.h"

#include <cmath>
#include <complex>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {

SweepInput input[kMaxSweepRows];
SweepOutput output[kMaxSweepRows];

constexpr SweepOutput kUnwritten = {123456789.0, -987654321.0};

std::uint64_t bits(double value)
{
    std::uint64_t result;
    std::memcpy(&result, &value, sizeof result);
    return result;
}

double sample(std::uint32_t &state, int exponent)
{
    state = state * 1664525u + 1013904223u;
    const double fraction = static_cast<double>(state) / 2147483648.0 - 1.0;
    return std::ldexp(fraction, exponent);
}

bool verify(unsigned count)
{
    for (auto &bin : output) {
        bin = kUnwritten;
    }

    sweep_product(input, output, count);
    const unsigned written = count <= kMaxSweepRows ? count : 0;
    for (unsigned i = 0; i < kMaxSweepRows; ++i) {
        SweepOutput expected = kUnwritten;
        if (i < written) {
            const auto &bin = input[i];
            const auto reference = std::complex<double>(bin.y_re, bin.y_im)
                                 * std::complex<double>(bin.inv_re, bin.inv_im);
            expected = {reference.real(), reference.imag()};
        }
        if (bits(output[i].h_re) != bits(expected.h_re) ||
            bits(output[i].h_im) != bits(expected.h_im)) {
            std::fprintf(stderr, "count=%u row=%u got=(%.17g,%.17g) expected=(%.17g,%.17g)\n",
                         count, i, output[i].h_re, output[i].h_im, expected.h_re, expected.h_im);
            return false;
        }
    }
    return true;
}

}  // namespace

int main()
{
    static_assert(std::numeric_limits<double>::is_iec559, "Requires binary64");
    std::uint32_t state = 0x04c5fb21u;
    for (unsigned i = 0; i < kMaxSweepRows; ++i) {
        int exponent = static_cast<int>(i % 201) - 100;
        input[i] = {sample(state, exponent), sample(state, exponent),
                    sample(state, exponent / 2), sample(state, exponent / 2)};
    }
    input[0] = {2.0, -3.0, -5.0, 7.0};
    input[1] = {0.0, 1.0, 0.0, 1.0};
    input[2] = {3.0, -2.0, -4.0, 6.0};
    input[3] = {2.0, 4.0, 3.0, 6.0};
    input[4] = {std::nextafter(1.0, 2.0), 1.0, std::nextafter(1.0, 0.0), 1.0};

    const unsigned counts[] = {0, 1, 17, kMaxSweepRows, kMaxSweepRows + 1};
    for (unsigned count : counts) {
        if (!verify(count)) {
            return 1;
        }
    }
    if (!verify(5) || output[0].h_re != 11.0 || output[0].h_im != 29.0 ||
        output[1].h_re != -1.0 || output[1].h_im != 0.0 ||
        output[2].h_re != 0.0 || output[2].h_im != 26.0 ||
        output[3].h_re != -18.0 || output[3].h_im != 24.0) {
        return 1;
    }

    std::puts("PASS: signed and cancellation cases, 32768 binary64 rows bit-for-bit, count and output bounds");
    return 0;
}
