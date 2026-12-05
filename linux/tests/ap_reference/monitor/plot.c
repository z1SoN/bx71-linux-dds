// 与板上编译同一份显示代码，读取 Monitor.csproj 生成的真实 Remix 包络和坐标轴。
#include "spectrum_plot.h"
#include "monitor_units.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

static void get(FILE *f, void *p, size_t bytes)
{
    if(fread(p, 1, bytes, f)!=bytes) { fprintf(stderr, "Truncated plot fixture\n"); exit(2); }
}

int main(int argc, char **argv)
{
    // 先独立检查变换本身，避免曲线和标签一起算错却通过屏幕自洽性检查。
    const double half_db=20*log10(.5);
    char label[32];
    if(fabs(axis_frequency(20.,200000.,.5,true)-2000.)>1e-8 ||
       axis_frequency(0.,200000.,.5,false)!=100000. ||
       level_coord(FFT_DB,-100,0,-200,0)!=500000 ||
       level_coord(FFT_FS,half_db,0,0,1)!=500000 ||
       level_coord(FFT_PERCENT,half_db,0,0,100)!=500000 ||
       level_coord(FFT_ASD,half_db,density_shift(FFT_ASD,100),0,1)!=50000 ||
       level_coord(FFT_PSD,-80,density_shift(FFT_PSD,100),-200,0)!=500000 ||
       wave_factor[WAVE_Q31]*.5!=1073741824.) return 3;
    frequency_text(label,sizeof label,FREQ_BIN,781250.,50000000./4096);
    if(strcmp(label,"64 Bin")) return 3;
    time_text(label,sizeof label,TIME_POINTS,.001,.01,400000);
    if(strcmp(label,"400 Sa")) return 3;
    FILE *f = argc == 2 ? fopen(argv[1], "rb") : NULL;
    if(!f) return 2;
    int32_t x[SPECTRUM_CAPACITY], y[SPECTRUM_CAPACITY];
    SpectrumScale scale = {0};
    unsigned cases = 0, points = 0, failed = 0;
    uint32_t width;
    while(fread(&width, sizeof width, 1, f)) {
        uint32_t bins, seq, count;
        double cfg[5];
        get(f, &bins, sizeof bins);
        get(f, &seq, sizeof seq);
        get(f, cfg, sizeof cfg);
        if(!bins || bins > 1048577 || !width || width > SPECTRUM_COLUMNS) return 2;
        float *values = malloc(bins * sizeof(float));
        if(!values) return 2;
        get(f, values, bins * sizeof(float));
        get(f, &count, sizeof count);
        SpectrumAxis axis = spectrum_axis(cfg[0], cfg[1], cfg[2], bins, cfg[0]>0);
        SpectrumLimits limits = {INFINITY, -INFINITY};
        spectrum_observe(&limits, &axis, values, 0, 0);
        SpectrumLimits live = spectrum_scale(&scale, limits, seq);
        unsigned actual = spectrum_is_zero(values,bins) ? 0 : spectrum_trace(&axis, values, bins, width, x, y);
        int bad = actual!=count || live.low!=cfg[3] || live.high!=cfg[4];
        for(unsigned j=0; j<count; j++) {
            int32_t expected[2];
            get(f, expected, sizeof expected);
            if(j>=actual || abs(x[j]-expected[0])>1 || y[j]!=expected[1]) bad=1;
        }
        if(bad) {
            fprintf(stderr, "Case %u: width %u, points %u/%u, range %g..%g/%g..%g\n",
                    cases,width,actual,count,live.low,live.high,cfg[3],cfg[4]);
            ++failed;
        }
        free(values);
        ++cases;
        points+=count;
    }
    fclose(f);
    printf("%u cases, %u points, %u failed\n", cases,points,failed);
    return failed || cases < 72;
}
