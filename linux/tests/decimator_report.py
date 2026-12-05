"""对照 BX71 数字回环的原始采样和板端 FFT。所有数值都来自本次保留的原码。"""
import base64,json,re,sys
from pathlib import Path
import numpy as np
from decimator_metrics import analyze,db,BANDS,N

def scene(file):
    r=json.loads(file.read_bytes())
    s=r['Spectra'][0]
    assert r['Decimation']==125 and r['SampleCount']==32768 and s['Window']=='AP-Equiripple'
    assert s['Coupling']=='AC' and s['LowPassHz']==100000 and not r['External']
    raw=np.frombuffer(base64.b64decode(r['RawQ31Base64']),'<i4')[::2]
    y=np.frombuffer(base64.b64decode(s['SpectrumDbfsBase64']),'<f8')
    x=np.frombuffer(base64.b64decode(s['MonitorFsBase64']),'<f8')
    w=np.polynomial.polynomial.polyval(-np.cos(2*np.pi*np.arange(x.size)/x.size),
        [.06372625603133489,.23940452419651895,.35000203221155923,.24817008904762164,
         .08582735035413477,.01242535720360149,.0004443909552289012])
    ref=np.abs(np.fft.rfft(x*w))*2/w.sum()
    ref[[0,-1]]/=np.sqrt(2)
    delta=max(abs(10**(y/20)-ref))
    assert delta<1e-11
    # 非整周期原现场用已知实际频率的正弦、余弦联合最小二乘，避免主瓣泄漏进谐波格。
    angle=2*np.pi*r['Outputs'][0]['FrequencyHz']*np.arange(len(raw))/r['SampleRateHz']
    basis=np.outer(angle,np.arange(1,11))
    design=np.column_stack([np.ones(len(raw)),np.cos(basis),np.sin(basis)])
    coeff=np.linalg.lstsq(design,raw/2**31,rcond=None)[0]
    harmonics=np.hypot(coeff[1:11],coeff[11:])
    stats=dict(thd_dBc=db(np.linalg.norm(harmonics[1:])/harmonics[0]),rails=int(np.count_nonzero((raw==2**31-1)|(raw==-2**31))),peak=s['PeakDbfs'],
               median=float(np.median(y[400:8193])),spur=float(max(y[400:8193])),error=float(delta))
    return y,stats,r['Outputs']

def high(path,mode):
    text=(path/f'high-{mode}.log').read_text()
    assert 'HIGH_RATE_PASS' in text
    ref=float(re.findall(r'LIVE [0-9.]+ [0-9.]+ gain ([0-9.]+)',text)[-1])
    data=np.fromfile(path/f'fold-{mode}.q31','<i4').reshape(2,N,2)[:,:,0]/2**31
    values=abs(np.fft.rfft(data,axis=1)[:,N-4*1659])*2/N
    check=[float(v) for v in re.findall(r'fold \d 0 ([-0-9.]+) dB',text)]
    assert np.allclose(20*np.log10(values/ref),check,atol=1e-4,rtol=0)
    return -db(np.sqrt(np.mean(values**2))/ref)

def plot(spectra):
    svg=['<svg viewBox="0 0 1040 340" role="img" aria-label="100 kHz 带宽实测频谱，左右两幅分别为旧版和新版">']
    for j,(y,color) in enumerate(zip(spectra,['#af5627','#006e70'])):
        x0=54+512*j
        def height(v):return 35+np.clip(-v,0,260)
        svg.append(f'<text x="{x0}" y="20" fill="{color}">{["V5.1.2","V5.2.0"][j]} · dBFS/bin</text>')
        for v in range(0,-251,-50):
            svg.append(f'<path d="M{x0} {height(v)}h446" stroke="#dbe3e5"/><text text-anchor="end" x="{x0-5}" y="{height(v)+4}">{v}</text>')
        for h in range(0,101,20):
            svg.append(f'<text x="{x0+h*4.46}" y="316" text-anchor="middle">{h}</text>')
        svg.append(f'<text x="{x0+435}" y="337">kHz</text>')
        # 每列画最大值与最小值，密集谐波不会因降采样绘图而消失。
        paths=[]
        for i,b in enumerate(np.array_split(y[:8193],446)):
            paths.append(f'M{x0+i} {height(max(b)):.2f}V{height(min(b)):.2f}')
        svg.append(f'<path d="{"".join(paths)}" stroke="{color}" fill="none"/>')
    return ''.join(svg)+'</svg>'

def main(root):
    sets=[analyze(root/f) for f in ('before','after')]
    counts=[]
    for d in BANDS:
        for name in ['tone','alias','backoff','quiet']:
            for i in range(2):
                a,b=[json.loads((root/f/f'{d}-{name}-{i}.json').read_bytes()) for f in ('before','after')]
                assert a['Outputs']==b['Outputs'] and a['Inputs']==b['Inputs']
                if name!='alias' or d!=2:assert b['DecimatorClipsSinceStart']==[0,0]
                if name=='alias' and d in (625,12):
                    nz=np.count_nonzero(np.frombuffer(base64.b64decode(b['RawQ31Base64']),'<i4')[::2])
                    counts.append(nz)
    for s,v in zip(sets,['old','new']):
        s[5000000]['alias']['rejection_dB']=high(root,v)
    scenes=[scene(root/(f+'-scene.json')) for f in ('before','after')]
    assert scenes[0][2]==scenes[1][2]
    m=[s[1] for s in scenes]
    (root/'results.json').write_text(json.dumps(dict(before=sets[0],after=sets[1],scene=m),indent=2,allow_nan=False))
    print(m)
    def pair(a,b,digits=1):
        def number(x):return '全零' if x is None else f'{x:.{digits}f}'
        return f'{number(a)} → <b>{number(b)}</b>'
    def table(cols):
        html='<table><tr><th>带宽</th>'+''.join(f'<th>{label}</th>' for label,_,_ in cols)+'</tr>'
        for bw in BANDS.values():
            html+=f'<tr><td>{bw/1000:g} kHz</td>'
            for _,name,k in cols:
                html+='<td>'+pair(*(s[bw][name][k] for s in sets),0 if k=='rails' else 1)+'</td>'
            html+='</tr>'
        return html+'</table>'
    html=f'''<!doctype html><html lang="zh-CN"><meta charset="utf-8"><title>BX71 抽取实测对比</title>
<style>body{{max-width:1080px;margin:36px auto;padding:0 20px;color:#182f39;font:16px/1.65 "Microsoft YaHei",sans-serif}}h1,h2{{line-height:1.35}}h2{{margin-top:32px}}small,b{{color:#006e70}}table{{width:100%;border-collapse:collapse;font-variant-numeric:tabular-nums;white-space:nowrap}}td,th{{text-align:right;padding:9px;border-bottom:1px solid #dbe3e5}}th{{background:#ecf4f4}}th:first-child,td:first-child{{text-align:left}}svg{{font:13px sans-serif;width:100%}}section{{overflow:auto}}@media print{{body{{font-size:13px;margin:0}}table,svg{{break-inside:avoid}}}}</style>
<small>BX71 · 2026-12-05 · PL 数字回环 · CH1</small><h1>数字抽取实测对比</h1>
<p>V5.1.2 → <b>V5.2.0</b>。原现场为 3475.361614 Hz 满幅正弦，TPDF 开启，400 kSa/s，32768 点 AP-Equiripple，AC 耦合，自动低通 100 kHz。两次采集的输出设置一致，帧起始相位可不同。</p>
<p>触轨样点 {pair(m[0]['rails'],m[1]['rails'],0)}。原码按实际频率联合拟合基波及第 2–10 次谐波，THD {pair(m[0]["thd_dBc"],m[1]["thd_dBc"])} dBc。4.883–100 kHz 频格中位数 {pair(m[0]['median'],m[1]['median'])} dBFS/bin，区间最高谱线 {pair(m[0]['spur'],m[1]['spur'])} dBFS。每帧另用 NumPy 对加窗后的监视波形复算，最大线性幅值差 {max(s['error'] for s in m):.3g} FS。</p>
{plot([s[0] for s in scenes])}
<h2>五档满幅正弦</h2><section>{table([('底噪中位数 dBFS/bin','tone','floor_dBFS_bin'),('THD dBc','tone','thd_dBc'),('THD+N dBc','tone','thdn_dBc'),('触轨点数','tone','rails')])}</section>
<p>每档两帧，每帧 8192 点，Q31 原码，矩形窗，频格功率平均。输入频率为 71 × Fs / 8192。THD 合计 2–10 次谐波，THD+N 合计测量带内除直流和基波外的全部频格。底噪中位数剔除直流和 1–10 次谐波，仍可能含更高次失真。触轨点按两帧 16384 点合计。</p>
<h2>折叠与低电平对照</h2><section>{table([('单音抑制 dB ↑','alias','rejection_dB'),('0.8 FS 的 THD dBc','backoff','thd_dBc'),('仅抖动带内 dBFS','quiet','quiet_dBFS')])}</section>
<p>单音为 0.8 FS。前四档注入 (1 − 1966/8192) × Fs，测第 1966 格。5 MHz 档用同一测试程序在旧、新 PL 上各注入 20.25146484375 MHz，以 100 MSa/s 原码确认激励，再测 25 MSa/s 下 4.74853515625 MHz 的折叠谱线。抑制为输入与折叠幅度之比，越大越好。单点测量不能代表全阻带保证值。新版折叠测试 CH1 两帧的非零码数在 20 kHz 档为 {counts[:2]}，在 1 MHz 档为 {counts[2:]}。零码或少量非零码产生的极小频格受量化限制，不能作为硬件动态范围。</p>
<p>仅抖动用零增益且 TPDF 开启。全零表示量化后本帧没有非零带内分量，不能据此推断模拟本底。另测 5 MHz 档 0.8 FS 方波时，末级计数器有过载记录。满幅正弦验证结果不适用于阶跃和多音峰值。测试未包含外部 ADC、DAC 和模拟前端，未独立测量时钟抖动。</p></html>'''
    (root/'BX71-AB.html').write_text(html,encoding='utf8')

if __name__=='__main__':main(Path(sys.argv[1]))
