#ifdef BX71_USE_FFTW3
#include <complex>
#include <fftw3.h>
#include <mutex>
#include <stdexcept>
#include <vector>

/* Linker wrapper (-Wl,--wrap=_Z6fw_fftRSt6vectorISt7complexIdESaIS1_EEb) or
 * explicit override when building Linux daemon with FFTW3 acceleration.
 * Preserves the exact fw_fft scaling convention (inverse divides by N). */
static std::mutex g_fftw_plan_mutex;

void bx71_fftw3_execute(std::vector<std::complex<double>> &data, bool inverse)
{
    const int n = static_cast<int>(data.size());
    if (n <= 0) throw std::invalid_argument("Invalid FFT length");
    fftw_plan plan = nullptr;
    {
        std::lock_guard<std::mutex> lk(g_fftw_plan_mutex);
        plan = fftw_plan_dft_1d(
            n,
            reinterpret_cast<fftw_complex *>(data.data()),
            reinterpret_cast<fftw_complex *>(data.data()),
            inverse ? FFTW_BACKWARD : FFTW_FORWARD,
            FFTW_ESTIMATE);
    }
    if (!plan) throw std::runtime_error("FFTW3 plan creation failed");
    fftw_execute(plan);
    {
        std::lock_guard<std::mutex> lk(g_fftw_plan_mutex);
        fftw_destroy_plan(plan);
    }
    if (inverse) {
        const double inv_n = 1.0 / static_cast<double>(n);
        for (auto &v : data) v *= inv_n;
    }
}

extern "C" void __wrap__Z6fw_fftRSt6vectorISt7complexIdESaIS1_EEb(
    std::vector<std::complex<double>> &data, bool inverse)
{
    bx71_fftw3_execute(data, inverse);
}
#endif
