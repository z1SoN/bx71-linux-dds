"""用三套真实入口分析相同的双通道 Q31 记录。分开报告线性谱、显示下限和各窗等效噪声带宽。"""
from pathlib import Path
import argparse, base64, hashlib, json, os, subprocess
import numpy as np

WINDOWS = {"Hann":"Hann", "AP-Equiripple":"Equiripple", "Blackman-Harris":"BlackmanHarris4",
           "Flat Top":"FlatTop", "Rectangular":"None","Blackman-Harris AP":"BlackmanHarris"}
def decode(text, dtype="<f8"):
    return np.frombuffer(base64.b64decode(text,validate=True),dtype)
def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()
def db(a):
    return 20*np.log10(np.maximum(1e-300,a))
def run(argv,name):
    env=dict(os.environ)
    env["PATH"]+=os.pathsep+"C:/msys64/mingw64/bin"
    with (out/(name+".log")).open("wb") as log:
        subprocess.run(argv,env=env,stdout=log,stderr=subprocess.STDOUT,check=True,timeout=120)

def capture(path):
    data=json.loads(path.read_bytes())
    codes=decode(data["RawQ31Base64"],"<i4").reshape((-1,2))
    x=decode(data["ChannelsFsBase64"][0])
    spectrum=data["Spectra"][0]
    if not (data["SampleRateHz"]==400000 and data["SampleCount"]==32768 and len(x)==32768 and
            not data["External"] and np.array_equal(x,codes[:,0]/2**31) and spectrum["AverageCount"]==1 and
            spectrum["Precision"]=="Precise" and spectrum["Coupling"]=="DC" and
            np.array_equal(x,decode(spectrum["MonitorFsBase64"]))):
        raise ValueError(f"Unexpected capture or input calibration {path}")
    return x,spectrum

def evaluate(args):
    files=[args.records/f"board-{i}.json" for i in range(len(WINDOWS))]
    captured=[capture(path) for path in files]
    n,rate=32768,400000
    k=np.arange(n)
    rng=np.random.default_rng(args.seed)
    fixtures={"same":captured[0][0], "coherent":.8*np.sin(2*np.pi*105*k/n),
              "noise":rng.normal(0,1e-5,n),
              "mixed":.08+.8*np.sin(2*np.pi*1282.3305826560204*k/rate+.49)+rng.normal(0,1e-5,n),
              "zero":np.zeros(n)}
    run(["dotnet",args.remix.resolve(),"--loopback",out,str(n),str(rate)],"loopback")
    silent=np.fromfile(out/"silent.i32","<i4")
    dither=np.fromfile(out/"dither24.i32","<i4")
    if len(silent)!=n or silent.any() or len(dither)!=n or set(np.unique(dither))!={-256,0,256}:
        raise ValueError("Unexpected Remix loopback output")
    fixtures["dither24"]=dither/2**31
    fixtures["zero"]=silent/2**31
    off=args.records/"off-0.json"
    if off.exists():
        fixtures["muted"]=capture(off)[0]
        files.append(off)
    jobs=[]
    for i,(name,kind) in enumerate(WINDOWS.items()):
        entries=fixtures.copy()
        pcm,spec=captured[i]
        if name!=spec["Window"]: raise ValueError(name)
        entries["board"]=pcm
        for stimulus,samples in entries.items():
            key=f"{stimulus}-{kind}"
            samples.astype("<f8").tofile(out/(key+".input"))
            jobs.append((key,name,kind,stimulus,spec,1,1))
        # 非恒定功率揭示“幅度平均”和“功率平均”的差别，同时覆盖预热和满四帧后的递推。
        for j,gain in enumerate((.2,1.,.05,.4,0.,.7)):
            key=f"avg{j}-{kind}"
            signal=(gain*fixtures["mixed"]+rng.normal(0,1e-6,n)).astype("<f8")
            signal.tofile(out/(key+".input"))
            jobs.append((key,name,kind,"average",spec,4,int(j==0)))
    (out/"cases.txt").write_text("".join(f"monitor {key} {n} {rate} {kind} {avg} {reset} {name}\n"
                                      for key,name,kind,_,_,avg,reset in jobs),encoding="ascii")
    (out/"steps.txt").write_text("",encoding="ascii")
    ap=args.install
    exe=out/"Original.exe"
    asm=[ap/f for f in ("AudioPrecision.Om.dll","AudioPrecision.API.dll")]
    run([Path(os.environ["WINDIR"])/"Microsoft.NET/Framework/v4.0.30319/csc.exe","/nologo",
         "/platform:x86","/optimize+","/out:"+str(exe),*["/r:"+str(f) for f in asm],
         Path(__file__).resolve().parents[1]/"Original.cs"],"build-ap")
    run([exe,ap,out],"AP")
    run([args.replay.resolve(),out],"BX")
    run(["dotnet",args.remix.resolve(),out],"Remix")
    report={"rate":rate,"length":n,"seed":args.seed,"failed":[],"cases":{},
            "sha256":{p.name:sha(p) for p in files+asm+[args.replay,args.remix,args.remix.parent/"ApxRemix.Core.dll"]}}
    for key,name,kind,stim,spec,avg,reset in jobs:
        def read(ext):
            return np.fromfile(out/(key+"."+ext),"<f8")
        window,amp=read("window.f64"),read("spectrum.f64")
        bx_w,bx_a=read("bx.window"),read("bx.linear")
        rm_w,rm_a,rm_db=read("remix.window"),np.sqrt(read("remix.power")),read("remix.db")
        freq=read("axis.f64")
        if not (np.array_equal(freq,read("remix.axis")) and np.array_equal(freq,np.arange(n//2+1)*rate/n)):
            raise ValueError(key+" axis")
        if not all(np.isfinite(a).all() for a in (window,amp,bx_a,bx_w,rm_a,rm_w,rm_db)):
            raise ValueError(key+" nonfinite input")
        ref=np.abs(np.fft.rfft(read("input")*window))*(2/window.sum())
        ref[[0,-1]]/=np.sqrt(2.)
        if reset:
            history=np.zeros_like(ref)
            count=0
        count=min(count+1,avg)
        history=history*(1.-1./count)+ref**2/count
        ref=np.sqrt(history)
        def delta(v):return float(np.max(np.abs(v-amp)))
        band=(freq>=20000)&(freq<=100000)
        visible=band & (amp>=1e-9)
        enbw=float(n*np.dot(window,window)/window.sum()**2)
        def power(a):return float(np.dot(a[band],a[band])/enbw)
        row=dict(bx_window_max=float(np.max(np.abs(window-bx_w))),
                 remix_window_max=float(np.max(np.abs(window-rm_w))),enbw_bins=enbw,
                 bx_max_fs=delta(bx_a),remix_max_fs=delta(rm_a),numpy_max_fs=delta(ref),
                 bx_visible_max_db=float(np.max(np.abs(db(amp[visible])-db(bx_a[visible])),initial=0)),
                 ap_band_power=power(amp),bx_band_power=power(bx_a),remix_band_power=power(rm_a),
                 ap_floor_db=float(np.median(db(amp[band]))),bx_floor_db=float(np.median(db(bx_a[band]))),
                 remix_floor_db=float(np.median(rm_db[band])),
                 below_display=int(np.sum(amp[band]<1e-9)),points=int(amp.size),
                 remix_db_error=float(np.max(np.abs(np.maximum(-180.,db(bx_a))-rm_db))))
        if stim in ("dither24","zero","muted"):
            row["ap_nonzero_bins"]=int(np.count_nonzero(amp))
            if not amp[band].any(): row["ap_floor_db"]=None
            if not bx_a[band].any(): row["bx_floor_db"]=None
            row["ap_db_p10_p90"]=np.percentile(db(amp[band]),[10,90]).tolist() if amp[band].any() else None
            row["remix_pinned"]=int(np.sum(rm_db[band]<=-180.))
            if stim=="zero" and (amp.any() or bx_a.any() or rm_a.any()):
                report["failed"].append(key+" zero")
        if stim=="board":
            actual=decode(spec["SpectrumLinearBase64"])
            row["hardware_max_fs"]=delta(actual)
            row["hardware_vs_host_max_fs"]=float(np.max(np.abs(actual-bx_a)))
            row["hardware_floor_db"]=float(np.median(db(actual[band])))
        if (row["bx_window_max"]>1e-12 or row["remix_window_max"]>1e-12 or
            max(row["bx_max_fs"],row["numpy_max_fs"],row["remix_max_fs"],row.get("hardware_max_fs",0.))>1e-10
            or row["remix_db_error"]>.001 or row["bx_visible_max_db"]>.001):
            report["failed"].append(key)
        if stim in ("mixed","noise") and abs(10*np.log10(row["bx_band_power"]/row["ap_band_power"]))>1e-5:
            report["failed"].append(key+" power")
        report["cases"][key]=row
        if stim in ("board","same","noise"): print(key,*[round(row[k],4) for k in ("ap_floor_db","bx_floor_db","remix_floor_db","enbw_bins")],row["bx_max_fs"])
    if args.plot:
        run([args.plot.resolve(),out/"remix.plots"],"plot")
        report["plot"]=(out/"plot.log").read_text().strip()
        report["sha256"][args.plot.name]=sha(args.plot)
        print(report["plot"])
    (out/"report.json").write_text(json.dumps(report,indent=2),encoding="utf8")
    print(len(jobs),"cases",report["failed"])
    if report["failed"]:raise SystemExit(1)

if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    for arg in ("records","replay","remix","output"):parser.add_argument(arg,type=Path)
    parser.add_argument("--install",type=Path,default=Path("C:/Program Files/Audio Precision/APx500 10.0"))
    parser.add_argument("--plot",type=Path,help="plot.c compiled with the panel src/ include directory")
    parser.add_argument("--seed",type=int,default=71051)
    args=parser.parse_args()
    out=args.output.resolve()
    out.mkdir(parents=True,exist_ok=False)
    evaluate(args)
