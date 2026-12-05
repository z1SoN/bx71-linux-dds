"""从 RTL 解包有符号量化系数，独立检查五档的线性通带和全部折叠带。"""
from pathlib import Path
import re
import numpy as np

rtl=Path(__file__).resolve().parent.parent/'rtl'

def unpack():
    hb=(rtl/'bx71_halfband.v').read_text(encoding='utf8')
    left=np.array([int(x) for x in re.findall(r':narrow=(-?\d+);',hb)])
    assert len(left)==8 and sum(left)==2**29
    # 还原 31 抽头，中心项 1/2，与最后一级分别展开成完整时域冲激响应。
    half=np.zeros(31)
    half[::2]=np.r_[left,left[::-1]]/2**31
    half[15]=.5
    text=(rtl/'precision_coeffs.vh').read_text(encoding='utf8')
    words={int(addr):int(value,16) for addr,value in re.findall(r"d(\d+): precision_bank=396'h([0-9a-f]+);",text)}
    for bank,(d,c,bw) in enumerate([(2,1,5e6),(12,3,1e6),(125,25,1e5),(312,78,4e4),(625,125,2e4)]):
        taps=[]
        for j in range(2 if not bank else 5):
            word=words[5*bank+j]
            for k in range(12):
                q=(word>>(33*k))&0x1ffffffff
                taps.append((q-2**33 if q>=2**32 else q)/2**32)
        yield d,c,bw,half,np.r_[taps,taps[-2::-1]]

def check():
    # 在每个输出采样率内取 8192 个等距点。输入 0..50 MHz，包含第一次二抽一的镜像。
    for d,c,bw,half,fir in unpack():
        n=8192
        h=np.abs(np.fft.rfft(half,n=2*n*d))
        g=np.abs(np.fft.fft(fir,n=n*(d//c)))
        peak=0.
        m=int(n*d*bw/50e6)
        for j in range(d+1):
            i=np.arange(max(0,n*j-m),min(n*d,n*j+m)+1)
            f=np.minimum(i,n*d-i)/(n*d)
            # 八次长度为 c 的滑动求和，硬件只先移掉 2 的整数幂。
            cic=(np.sinc(c*f)/np.sinc(f)*c)**8/2**((c**8).bit_length()-1)
            y=h[i]*cic*g[i%len(g)]
            if not j:
                lo,hi=20*np.log10([min(y),max(y)])
                assert -.0001<lo<=hi<0
            elif max(y)>peak:peak=max(y);freq=i[np.argmax(y)]*50e6/(n*d)
        reject=-20*np.log10(peak)
        print(f'D={d} pass={lo:.9f}..{hi:.9f} dB worst fold={reject:.2f} dB at {freq:.2f} Hz')
        assert reject>=150
    print('RESPONSE_PASS')

if __name__=='__main__':check()
