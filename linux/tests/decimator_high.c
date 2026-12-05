/* 在独占数字回环上补测高频。老 PL 和新 PL 分别按自身版本头编译，同一控制和 DMA 路径。
 * 先用 100 MS/s 的 live 记录证明连续 NCO 非零，再测 25 MS/s 抽取后的折叠量。 */
#include "bx71_hw.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
static int32_t xy[2*8192];
static double level(unsigned k,unsigned lane) {
    double re=0,im=0;
    for(unsigned i=0;i<8192;i++) {
        double a=6.283185307179586*(i*k%8192)/8192;
        double v=xy[2*i+lane]/2147483648.;
        re+=v*cos(a); im+=v*sin(a);
    }
    return hypot(re,im)/4096;
}
int main(void) {
    bx71_hw_t *hw=bx71_hw_open(BX71_HW_MODE_HARDWARE);
    if(!hw)return 2;
    bx71_hw_caps_t caps;
    if(bx71_hw_get_caps(hw,&caps) || caps.pl_version!=BX71_PL_VERSION || (caps.caps_flags&BX71_CAP_CONVERTER_IO))return 3;
    printf("PL=%08x\n",caps.pl_version);
    bx71_io_t cfg={0};
    cfg.rate_hz=25000000;
    for(int i=0;i<2;i++)cfg.out[i]=(bx71_output_t){25000000.,.8,0,0,0,1,1,0};
    cfg.out[1].hz=25000001.;
    if(!bx71_hw_io_set(hw,&cfg,3))return 4;
    bx71_sequence_t seq={8192,1,BX71_SEQ_INDEPENDENT|BX71_SEQ_LIVE,512,100000.,.8,NULL};
    bx71_integrals_t m={0};
    for(int pass=0;pass<2;pass++) {
        unsigned k[2]={pass?1659:2048,pass?1661:2048};
        for(int i=0;i<2;i++)cfg.out[i].hz=100000000.*k[i]/8192.;
        if(bx71_hw_io_set(hw,&cfg,3) || bx71_hw_sequence(hw,&seq,xy,&m))return 5;
        double ref[2]={level(k[0],0),level(k[1],1)};
        printf("LIVE %.6f %.6f gain %.10f %.10f\n",cfg.out[0].hz,cfg.out[1].hz,ref[0],ref[1]);
        if(fabs(ref[0]-.8)>1e-6 || fabs(ref[1]-.8)>1e-6)return 6;
        if(!pass)continue;
        bx71_capture_info_t info={0};
        for(int j=0;j<2;j++) {
            if(bx71_hw_io_capture(hw,xy,8192,&info))return 7;
            for(int i=0;i<2;i++)printf("fold %d %d %.6f dB\n",j,i,20*log10(level(8192-4*k[i],i)/ref[i]));
            if(fwrite(xy,sizeof(xy),1,stderr)!=1)return 8;
        }
    }
    bx71_hw_close(hw);
    puts("HIGH_RATE_PASS");
    return 0;
}
