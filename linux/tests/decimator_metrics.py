"""从板端双通道原码重算五档对照。矩形窗相干频点，不设显示下限，不补偿增益。"""
import base64
import json
import sys
from pathlib import Path
import numpy as np

N=8192
BANDS={625:20000,312:40000,125:100000,12:1000000,2:5000000}

def db(a):
    return None if a==0 else float(20*np.log10(a))

def measure(folder,d,name):
    records=[json.loads((folder/f'{d}-{name}-{i}.json').read_bytes()) for i in range(2)]
    fs=50e6/d
    last=int(N*BANDS[d]/fs)
    frames=[]
    for rec in records:
        assert rec['SampleCount']==N and rec['Decimation']==d and not rec['External']
        assert rec['SampleRateHz']==round(fs)
        out=rec['Outputs'][0]
        assert out['Dither'] and out['Enabled'] and out['OutputEnabled'] and out['OffsetFs']==0
        assert out['Gain']==dict(tone=1.,backoff=.8,quiet=0.,alias=.8)[name]
        k=out['FrequencyHz']*N/fs
        assert abs(k-round(k))<1e-7
        assert round(k)==(2211 if d==2 else N-int(.24*N)) if name=='alias' else round(k)==71
        assert out['WaveType']==int(d==2 and name=='alias')
        data=np.frombuffer(base64.b64decode(rec['RawQ31Base64'],validate=True),'<i4').reshape(N,2)
        frames.append(data[:,0])
    x=np.asarray(frames,dtype=np.float64)/2**31
    # 同一频格两帧先平均功率。直流不计入噪声和失真。
    bins=np.sqrt(np.mean(abs(np.fft.rfft(x,axis=1)*2/N)**2,axis=0))
    signal=bins[71]
    h=np.arange(2,11)*71
    band=bins[1:last+1]
    mask=np.ones(last,dtype=bool)
    mask[np.arange(1,11)*71-1]=False
    row={'input_Hz':out['FrequencyHz'],'rails':int(np.count_nonzero((x==-1)|(x==1-2**-31))),
         'stream_clips':[r.get('DecimatorClipsSinceStart') for r in records]}
    if name=='alias':
        # 旧版最初的方波测试包含高次折叠，仅记录观测值。独立单音对照由 decimator_high.c 提供。
        if d==2:row['square_fold_dBFS']=db(bins[N-3*2211])
        else:row['rejection_dB']=-db(bins[round(N-k)]/.8) if bins[round(N-k)] else None
    elif name=='quiet':
        row['quiet_dBFS']=db(np.linalg.norm(band))
        row['nonzero']=int(np.count_nonzero(x))
    else:
        assert .79<signal<1.01
        row.update(peak_dBFS=db(signal),floor_dBFS_bin=db(np.median(band[mask])),
                   thd_dBc=db(np.linalg.norm(bins[h])/signal),
                   thdn_dBc=db(np.linalg.norm(np.delete(band,70))/signal),
                   spur_dBFS=db(np.max(np.delete(band,70))))
    return row

def analyze(folder):
    results={}
    for d,bw in BANDS.items():
        r={name:measure(folder,d,name) for name in ['tone','quiet','backoff','alias']}
        results[bw]=r
        print(bw,*[round(v,2) if v is not None else 'zero' for v in
            [r['tone'][key] for key in ['peak_dBFS','floor_dBFS_bin','thd_dBc','thdn_dBc','spur_dBFS','rails']]+
            [r['quiet']['quiet_dBFS'],r['backoff']['thd_dBc'],r['alias'].get('rejection_dB')]])
    (folder/'metrics.json').write_text(json.dumps(results,indent=2,allow_nan=False))
    return results

if __name__=='__main__':
    for arg in sys.argv[1:]:analyze(Path(arg))
