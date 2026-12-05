// 等长混合基 FFT。连续扫频常用 10,240 / 5,120 等点数。把 N 分解为小因子后
// 可直接保留原频格，无需把每一次变换变成三次更长的卷积 FFT。
#include "measure_math.hpp"
#include <array>

namespace sweep_dsp {
namespace {
using Factors = std::array<int,32>;

struct MixedFft {
    const int n;
    const Factors &factors;
    const Spectrum &roots;

    // 输入按 stride 跳读，r 路子变换在输出中连续存放。合并前只暂存当前频格的 r 个值。
    void run(const Complex *src, Complex *dst, int size, int stride, int level) const
    {
        if (size>=1024) checkpoint();
        const int r=factors[level], m=size/r;
        if(m==1) {
            for(int j=0;j<r;++j) dst[j]=src[j*stride];
        } else {
            for(int j=0;j<r;++j)
                run(src+j*stride,dst+j*m,m,stride*r,level+1);
        }
        std::array<Complex,13> bin;
        for(int k=0;k<m;++k) {
            for(int j=0;j<r;++j) bin[j]=dst[j*m+k];
            // X[k+t*m] = sum_j Xj[k] W_N ^ (j * (k+t*m) * stride)
            for(int t=0;t<r;++t) {
                const int out=k+t*m, step=out*stride;
                double real=bin[0].real(),imag=bin[0].imag();
                int a=step;
                for(int j=1;j<r;++j) {
                    const auto z=bin[j], w=roots[a];
                    real+=z.real()*w.real()-z.imag()*w.imag();
                    imag+=z.real()*w.imag()+z.imag()*w.real();
                    a+=step;
                    if(a>=n)a-=n;
                }
                dst[out]={real,imag};
            }
        }
    }
};
} // namespace

bool mixed_fft(Spectrum &data,bool inverse)
{
    const int n=static_cast<int>(data.size());
    if(n<2 || n>4000000) return false;
    int rest=n, count=0;
    Factors factors{};
    for(int r : {4,2,3,5,7,11,13}) {
        while(rest%r==0) { factors[count++]=r; rest/=r; }
    }
    // 有较大质因子时仍用 Bluestein。回退前绝不改动输入。
    if(rest!=1)return false;
    Spectrum roots(n),out(n);
    const double angle=(inverse?tau:-tau)/n;
    const Complex step=std::polar(1.,angle);
    for(int k=0;k<n;k++) {
        if((k&16383)==0)checkpoint();
        // 每 64 个旋转因子重新计算一次绝对相位，限制递推舍入漂移。
        roots[k]=(k&63) ? roots[k-1]*step : std::polar(1.,k*angle);
    }
    MixedFft{n,factors,roots}.run(data.data(),out.data(),n,1,0);
    if(inverse)for(auto &z:out)z/=double(n);
    data.swap(out);
    return true;
}
} // namespace sweep_dsp
