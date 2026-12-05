"""生成 BX71 五档多级抽取系数。频率单位为中间采样率的周期/样点。"""
from pathlib import Path
import numpy as np

# 半带固定中心 1/2，在 0..5 MHz 拟合。对称性同时约束 45..50 MHz。
def halfband():
    f=np.linspace(0,.05,2001)
    a=2*np.cos(2*np.pi*f[:,None]*np.arange(15,0,-2))
    q=np.rint(np.linalg.lstsq(a,np.full(len(f),.5),rcond=1e-13)[0]*2**31).astype(int)
    q[-1]+=2**29-q.sum()
    return q

def design(d,c,r,n):
    # CIC 宽字先按 2^k 移位，其余非二次幂归一化并入 FIR，避免 Q16 倒数误差。
    k=(c**8).bit_length()-1
    edge={2:.2,12:.24}.get(d,.25)
    p=np.linspace(0,edge/r,1201)
    s=np.linspace((1-edge)/r,.5,2401)
    f=np.r_[p,s]
    a=2*np.cos(2*np.pi*f[:,None]*np.arange(n//2+1))
    a[:,0]=1
    h=(np.sinc(p)/np.sinc(p/c))**8*(c**8/2**k)
    h*=.5+2*np.cos(2*np.pi*p[:,None]/(2*c)*np.arange(15,0,-2))@halfband()/2**31
    a[:len(p)]*=h[:,None]
    # 预留约 0.000004 dB，避免补偿纹波和中间舍入把满幅正弦推上 Q31 端点。
    q=np.rint(np.linalg.lstsq(a,np.r_[np.full(len(p),.9999995),np.zeros(len(s))],rcond=1e-13)[0]*2**32).astype(np.int64)
    y=a@q/2**32
    db=20*np.log10(np.maximum(abs(y),1e-30))
    print(d,c,k,db[:len(p)].min(),db[:len(p)].max(),db[len(p):].max(),max(abs(q)))
    assert max(abs(q))<2**32 and max(db[:len(p)])<0 and min(db[:len(p)])>-.0001 and max(db[len(p):]) < -150
    return q[::-1]

if __name__=='__main__':
    lines=['// make_precision.py 生成。每个字含 12 个有符号 Q32 系数，最低位对应最外侧抽头。',
           'function [395:0] precision_bank;', 'input [4:0] address;', 'begin case(address)']
    print(halfband())
    for bank,(d,c,r,n) in enumerate([(2,1,2,47),(12,3,4,119),(125,25,5,119),(312,78,4,119),(625,125,5,119)]):
        q=design(d,c,r,n)
        for j in range(len(q)//12):
            word=sum((int(v)&((1<<33)-1))<<(33*i) for i,v in enumerate(q[12*j:12*j+12]))
            lines.append(f"5'd{5*bank+j}: precision_bank=396'h{word:099x};")
    lines+=['default: precision_bank=0;','endcase end endfunction','']
    Path(__file__).with_name('precision_coeffs.vh').write_text('\n'.join(lines),encoding='utf8')

