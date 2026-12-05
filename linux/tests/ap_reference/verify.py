"""Windows 离线对照。两个独立进程只共享输入，结果保留在新目录。依赖 NumPy。"""
import argparse
import base64
import hashlib
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import sys

import numpy as np


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def generate(root, seed):
    rng = np.random.default_rng(seed)
    cases = []
    for n in (256, 4096, 32768):
        i = np.arange(n)
        # 整格校准，另用带 DC、非整格、弱邻音和噪声的帧暴露谱泄漏。
        signals = [0.5*np.sin(2*np.pi*17*i/n),
                   .13 + .51*np.sin(2*np.pi*21.32*i/n+.4) + .004*np.cos(2*np.pi*25*i/n)
                   + rng.normal(0, .001, n)]
        for j, x in enumerate(signals):
            for ap, bx in (("None","Rectangular"), ("Hann","Hann"),
                           ("BlackmanHarris","Blackman-Harris AP"), ("BlackmanHarris4","Blackman-Harris"), ("FlatTop","Flat Top"),
                           ("Equiripple","AP-Equiripple")):
                key = f"fft-{n}-{j}-{ap}"
                x.astype("<f8").tofile(root / (key+".input"))
                cases.append(f"fft {key} {n} {ap} {bx}")
    # 强主音位于 Fs/8，弱音位于 Fs/4，主音的两个半周严格反号。
    # 合成数据直接从 Q31 整数产生，区分前端舍入和峰值显示下限。
    x=np.array([616354816,1488012160,1488012160,616354816],dtype=np.int64)
    for main in (0,1):
        for level in (0,1,4,16,32,64,128):
            key=f"depth-{main}-{level}"
            codes=main*np.tile(np.r_[x,-x],512)+level*np.tile([1,0,-1,0],1024)
            (codes/2**31).astype("<f8").tofile(root/(key+".input"))
            cases.append(f"fft {key} 4096 None Rectangular")
    # 相位用非整格、奇数帧、跨正负 180 度与频率门限两侧的输入。
    for j,(n,k,delta,offset) in enumerate(((4096,121.4,-.79,0.),(2881,61.26,2.83,0.),
            (2880,60.08,-3.14,0.),(256,21.4,3.14,0.),(4096,200.2,.37,.15),(4096,200.2,.37,.25))):
        t=2*np.pi*np.arange(n)/n
        key=f"phase-{j}"
        np.column_stack((10400*np.sin(t*k+.52),6520*np.sin(t*(k+offset)+.52+delta)+1800)).astype(
            "<i2").tofile(root/(key+".input"))
        cases.append(f"phase {key}")
    # Fs/4 处直接用四个整数采样，避免 sin(pi) 的舍入掩盖零虚部。
    quarter = np.tile([8192,0,-8192,0],1024)
    for shift in range(4):
        key=f"phase-quarter-{shift}"
        np.column_stack((quarter,np.roll(quarter,shift))).astype("<i2").tofile(root/(key+".input"))
        cases.append(f"phase {key}")
    for frames in (1, 4, 7):
        for j in range(2):
            n = 4096 + (frames-1)*2048
            x = rng.integers(-10000, 10000, n) + 3000*j
            y = np.zeros(n, dtype=int)
            y[8:] = x[:-8]//2
            if j:
                y[11:] += x[:-11]//8
                y += rng.integers(-900,900,n) - 1100
            key = f"tf-{frames}-{j}"
            np.column_stack((x,y)).astype("<i2").tofile(root/(key+".input"))
            cases.append(f"tf {key} {frames}")
            # 单独激励低 16 位。若任何一端仍悄悄降到 Q15，本组会出现可测偏差。
            pair = np.column_stack((x,y))*65536 + rng.integers(0,65536,(n,2))
            key = f"tf32-{frames}-{j}"
            pair.astype("<i4").tofile(root/(key+".input"))
            cases.append(f"tf32 {key} {frames}")
    for kind, cutoff in (("Highpass",400), ("Lowpass",20000)):
        cases.append(f"filter {kind} {kind} {cutoff}")
    # 起点前 50 ms 是 AP 默认搜索边界。第二组频率用来区分向外取格和四舍五入。
    for low, high in ((20,20000),(21.9,19821.1)):
        for j,(early,gain,direct) in enumerate(((0,0,12),(-2160,4,12),(-2880,1.5,12),
                                                 (-2880,4,12),(-3744,-3.7,37),(-2544,-5.1,91))):
            cases.append(f"sweep sweep-{low}-{j} {low} {high} {early} {gain} {direct}")
    for rate, start, stop, duration in [(44100,135,9150,.31), (48000,20,18000,.5),
                                        (96000,47,20321,.203), (48000,60,12000,.20003125),
                                        (48000,101,13791,9600.5/48000), (44100,74,11100,13012.5/44100)]:
        for kind in (0,1):
            key = f"chirp-{kind}-{rate}-{start}"
            t0 = -min(.05, duration*.1) if kind==0 else 0.
            end = min(.49*rate,stop*1.05) if kind==0 else min(.5*rate,stop*1.1)
            (root/(key+".input")).write_bytes(struct.pack("<6d",rate,t0,duration,start,stop,end))
            cases.append(f"chirp {key} {kind}")
    (root/"cases.txt").write_text("\n".join(cases)+"\n",encoding="ascii")
    return cases


def compare(root, cases):
    # 窗、滤波器和激励按双精度比较。单精度 FFT 从线性幅值比较，避免对数放大近零噪声。
    # 传递函数沿用 transfer_reference/compare.cpp 的增益、相位及相干度门限。
    report = {}
    # 原版数组与仪表发布的有效性不同，单独保留全部差异，不能把缺测当零。
    display_differences = {}
    lock_in = {}
    def check(metric, a, b, limit):
        x, y = np.asarray(a), np.asarray(b)
        if x.shape!=y.shape or x.size==0:
            raise ValueError(f"{metric} length {x.shape} != {y.shape}")
        errors = np.abs(x-y)
        if not np.isfinite(errors).all():
            raise ValueError(f"{metric} nonfinite result")
        index = int(errors.argmax())
        report.setdefault(key,{})[metric] = dict(points=int(x.size), failed=int((errors>limit).sum()),
            exact=int((x==y).sum()), maximum=float(errors.flat[index]), index=index, limit=limit,
            ap=float(x.flat[index]), bx=float(y.flat[index]))

    for case in cases:
        mode, key, *args = case.split()
        def read(ext):
            return np.fromfile(root/(key+"."+ext),dtype="<f8")
        try:
            if mode=="fft":
                meta=json.loads((root/(key+".bx.json")).read_bytes())
                db=read("bx.db")
                check("axis_Hz",read("axis.f64"),np.arange(len(db))*meta["BinHz"],0)
                check("window",read("window.f64"),read("bx.window"),1e-12)
                fs=read("bx.linear")
                check("linear_FS",read("spectrum.f64"),fs,1e-10)
                check("published_FS",fs,np.power(10.,db/20.),1e-13)
                if key.startswith("depth-"):
                    target=int(key.split("-")[-1])
                    check("quarter_LSB",target,fs[1024]*2**31,.01)
                    check("original_LSB",target,read("spectrum.f64")[1024]*2**31,.01)
            elif mode=="filter":
                impulse=read("bx.impulse")
                # 直接投影单位脉冲响应，取功率增益。计算频率无需落在 FFT 整格。
                w=2*np.pi*read("hz.f64")/48000
                gains=np.exp(-1j*np.outer(w,np.arange(impulse.size))) @ impulse
                check("power_gain",read("gain.f64")**2,np.abs(gains)**2,1e-10)
            elif mode=="chirp":
                ap, bx = read("signal.f64"), read("bx.signal")
                check("count",len(ap),len(bx),0)
                check("drive_FS",ap,bx,1e-10)
            elif mode=="sweep":
                r=json.loads((root/(key+".bx.json")).read_bytes())
                def decode(field):
                    return np.frombuffer(base64.b64decode(field,validate=True),dtype="<f8")
                sp=r["MeasuredSpectrum"]
                delay=read("delay.f64")
                check("delay_samples",delay[0],r["EstimatedDelaySamples"],0)
                check("fractional_samples",delay[1],r["EstimatedDelayMs"]*48,.004)
                check("ir_ratio",read("ir.f64"),decode(r["ImpulseResponse"]),2e-7)
                check("ir_seconds",read("time.f64"),decode(r["ImpulseTimeMs"])/1000,1e-12)
                check("sweep_Hz",read("LinFreqAxis.f64"),decode(sp["Frequencies"]),1e-9)
                check("level_FS",read("Level.f64"),10**(decode(sp["LevelDbfs"])/20),2e-7)
            elif mode=="phase32":
                row=json.loads((root/(key+".bx.json")).read_bytes())
                phase=float(read("phase.f64")[1])
                # 同时保存默认锁相的偏差，不能把开关打开后的结果算作默认行为。
                lock_in[key]=dict(hz=row["Hz"], ap=phase, bx=row["LockIn"],
                                  error_deg=abs(math.remainder(phase-row["LockIn"],360)))
                check("defined",int(np.isfinite(phase)),int(row["Worksheet"] is not None),0)
                if np.isfinite(phase) and row["Worksheet"] is not None:
                    check("worksheet_degrees",phase,row["Worksheet"]+360*round((phase-row["Worksheet"])/360),1e-9)
            elif mode=="phase":
                bx=read("bx.phase")
                phase=read("phase.f64")[1]
                check("bins",read("bins.f64"),bx[:2],1e-10)
                check("defined",int(np.isfinite(phase)),int(np.isfinite(bx[2])),0)
                if np.isfinite(phase):
                    check("degrees",phase,bx[2]+360*np.rint((phase-bx[2])/360),1e-9)
            elif mode in ("tf","tf32"):
                curves=json.loads((root/(key+".bx.json")).read_bytes())
                raw=curves["H1"]["RawEstimator"]
                for field in ("H1","H2","FrfMag","Coherence"):
                    values=np.frombuffer(base64.b64decode(raw[field],validate=True),dtype="<f8")
                    check("raw_"+field,read(field+".f64"),values,1e-9)
                for kind in ("H1","H2","MagnitudeOnly"):
                    curve=curves[kind]
                    points=curve["Points"]
                    hz=np.array([x["FrequencyHz"] for x in points])
                    bins=np.rint(hz*4096/48000).astype(int)
                    check(kind+"_Hz",bins*48000/4096,hz,0)
                    # 用仪表返回的参考 PSD 和阈值独立核对弱频格遮罩。原版估计仍逐格比满。
                    usable=np.array([x["IsValid"] for x in points])
                    power=np.array([x["ReferencePsd"] for x in points])*int(args[0])*48000*4096*(3/8)/4
                    check(kind+"_gate",(power>=curve["ReferencePowerThreshold"]).astype(int),usable.astype(int),0)
                    if not usable.all() or int(args[0])==1:
                        display_differences[key+"-"+kind]=dict(masked_bins=bins[~usable].tolist(),
                            single_frame_coherence_hidden=int(args[0])==1)
                    for valid,point in zip(usable,points):
                        if not valid and any(point[k] is not None for k in ("GainDb","PhaseDeg","Coherence")):
                            raise ValueError("Invalid point was published")
                        if int(args[0])==1 and point["Coherence"] is not None:
                            raise ValueError("Single-frame coherence should be withheld")
                    points=[p for p,valid in zip(points,usable) if valid]
                    bins=bins[usable]
                    if kind=="MagnitudeOnly":
                        h=read("FrfMag.f64")[bins]
                    else:
                        h=read(kind+".f64").view("<c16")[bins]
                        phase=np.array([x["PhaseDeg"] for x in points],float)
                        check(kind+"_degrees",np.angle(h,deg=True),phase+360*np.rint(
                              (np.angle(h,deg=True)-phase)/360),.001)
                    check(kind+"_dB",20*np.log10(abs(h)),[x["GainDb"] for x in points],.0001)
                    if int(args[0])>=2:
                        check(kind+"_coherence",read("Coherence.f64")[bins],
                              [x["Coherence"] for x in points],1e-5)
            else:
                raise ValueError("Unknown case "+mode)
        except (ValueError,TypeError,OSError,KeyError,IndexError) as error:
            report.setdefault(key,{})["error"]=str(error)
    return report,display_differences,lock_in


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("replay",type=Path)
    p.add_argument("output",type=Path)
    p.add_argument("--install",type=Path,default=Path("C:/Program Files/Audio Precision/APx500 10.0"))
    p.add_argument("--seed",type=int,default=71037)
    args=p.parse_args()
    root=args.output.resolve()
    root.mkdir(exist_ok=False,parents=True)
    cases=generate(root,args.seed)
    files=[args.install/name for name in ("AudioPrecision.Om.dll","AudioPrecision.API.dll","APxRT.dll")]
    signature={str(path):digest(path) for path in files+[args.replay,args.replay.parent/"libbx71_hw.dll"]}
    env=os.environ.copy()
    env["PATH"]+=os.pathsep+"C:/msys64/mingw64/bin"
    csc=Path(os.environ["WINDIR"])/"Microsoft.NET/Framework/v4.0.30319/csc.exe"
    probe=root/"Original.exe"
    subprocess.run([csc,"/nologo","/platform:x86","/optimize+","/out:"+str(probe),
                    *["/r:"+str(f) for f in files[:2]],Path(__file__).resolve().with_name("Original.cs")],check=True)
    subprocess.run([args.replay.resolve(),root,"--steps"],cwd=root,env=env,check=True)
    steps=(root/"steps.txt").read_text(encoding="ascii").splitlines()
    if len(steps)!=48:
        raise RuntimeError(f"Expected 48 paired Q31 steps, got {len(steps)}")
    cases.extend(steps)
    inputs={f.name:digest(f) for f in [root/"cases.txt",root/"steps.txt",*sorted(root.glob("*.input"))]}
    codes={}
    for name,cmd in (("AP",[probe,args.install,root]),("BX",[args.replay.resolve(),root])):
        with (root/(name+".log")).open("wb") as log:
            codes[name]=subprocess.run(cmd,cwd=root,env=env,stdout=log,stderr=subprocess.STDOUT).returncode
        if name=="AP":
            for suffix in ("*.reference.f64","*.record.f64"):
                inputs.update({f.name:digest(f) for f in root.glob(suffix)})
        if any(digest(root/f)!=h for f,h in inputs.items()):
            raise RuntimeError("Input was modified by "+name)
    results,differences,lock_in=compare(root,cases)
    failed=[k for k,m in results.items() if "error" in m or any(v["failed"] for v in m.values())]
    report=dict(seed=args.seed,sha256=signature,inputs=inputs,processes=codes,case_count=len(cases),
                failed=failed,results=results,display_differences=differences,default_lock_in=lock_in)
    (root/"report.json").write_text(json.dumps(report,indent=2),encoding="utf8")
    print(codes,len(cases),"cases",len(failed),"failed",failed,"display differences",len(differences))
    return int(bool(failed) or any(codes.values()) or len(results)!=len(cases))


if __name__=="__main__":
    sys.exit(main())
