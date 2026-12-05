"""通过实际测量服务验证 Q31 输入、双通道采集与完整频谱。保存的板端回包可离线复验。"""
import argparse
import base64
import json
import math
import os
import subprocess
from pathlib import Path

import numpy as np


def stimuli():
    # 强音恰好在 Fs/8，两个半周反号，理想偶次谐波严格为零。
    main = np.array([616354816,1488012160,1488012160,616354816], dtype=np.int64)
    for n in (256, 4096):
        for code in (0,1,4,16,32,64,128):
            yield f"pair-{n}-{code}", np.tile(np.r_[main,-main], n//8)+np.tile([code,0,-code,0],n//4)
    rng = np.random.default_rng(413840)
    for n in (512,1024,2048,4096):
        yield f"random-{n}",rng.integers(-2**31,2**31,n,dtype=np.int64)


def request(codes,precision):
    samples=(codes/2**31).tolist()
    return dict(Kind="awg",Samples=len(samples),Divisor=1,Waveforms=[samples],BenchSpectrum=True,
                Window="Rectangular",Precision=precision,IncludeLinear=True,RefinePeak=False)


def unpack(s,kind="<f8"):
    return np.frombuffer(base64.b64decode(s,validate=True),kind)


def error_lsb(frame,codes):
    ref=np.abs(np.fft.rfft(codes/2**31))*2/len(codes)
    ref[[0,-1]]/=math.sqrt(2)
    data=unpack(frame["SpectrumLinearBase64"])
    if len(data)!=len(ref) or not np.isfinite(data).all():
        raise ValueError("Truncated or invalid spectrum")
    return float(np.max(np.abs(data-ref))*2**31)


def check_pair(frame,codes):
    n=len(codes)
    raw=unpack(frame["RawQ31Base64"],"<i4").reshape(-1,2)
    if not np.array_equal(raw,np.column_stack((codes,codes))):
        raise ValueError("DMA returned different Q31 codes")
    if frame["LastTick"]-frame["FirstTick"]!=n-1 or len(frame["Spectra"])!=2:
        raise ValueError("Non-contiguous samples or missing channel")
    errors=[]
    for channel in frame["Spectra"]:
        if channel["SpectrumBackend"]!="CPU-FP64":
            raise ValueError("Wrong FFT backend")
        errors.append(error_lsb(channel,codes))
        if errors[-1]>.01:
            raise ValueError(f"FFT error {errors[-1]} LSB")
    return max(errors)


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("daemon",type=Path)
    parser.add_argument("out",type=Path)
    args=parser.parse_args()
    args.out.mkdir(parents=True,exist_ok=False)
    env=os.environ.copy()
    if os.name=="nt":
        env["PATH"]+=os.pathsep+"C:/msys64/mingw64/bin"

    def run(name,op,req,error=False):
        src=args.out/(name+".req")
        dest=args.out/(name+".json")
        src.write_bytes((op+"\n"+json.dumps(req)).encode())
        proc=subprocess.run([args.daemon,"--mode","sim","--once",src,dest],env=env,timeout=30)
        data=dest.read_bytes()
        if error:
            if not data.startswith(b"!BX71ERROR"):
                raise ValueError("Invalid request accepted")
            return
        proc.check_returncode()
        return json.loads(data)

    results={}
    for name,codes in stimuli():
        pair=run(name,"io_sequence",request(codes,"Precise"))
        results[name]=check_pair(pair,codes)
        rta=run("rta-"+name,"rta_fft",dict(SamplesQ31=codes.tolist(),IncludeLinear=True,Window="Rectangular"))
        if error_lsb(rta,codes)>.01:raise ValueError("RTA input lost low bits")
    _,codes=list(stimuli())[8]
    compare=run("compare","io_sequence",request(codes,"Compare"))
    check_pair(compare,codes)
    for spectrum in compare["Spectra"]:
        if unpack(spectrum["Comparison"]["SpectrumLinearBase64"])[1024]!=0:
            raise ValueError("FP32 negative control failed")
        if abs(unpack(spectrum["SpectrumDbfsBase64"])[1024]+186.63859731166835)>1e-5:
            raise ValueError("Precision display floor")
    for name,req in [("retired-mode",request(codes,"Wide")),
                     ("retired-reference",dict(request(codes,"Compare"),CompareAgainst="Wide"))]:
        run(name,"io_sequence",req,error=True)
    # 在接近满量程的直流上叠加单码交流。用总功率减直流功率会吞掉这一读数。
    small=2**30+np.tile([1,-1],128)
    meter=run("ac-on-dc","io_sequence",request(small,"Precise"))["Spectra"][0]["Meters"]
    if meter["AcRmsFs"] != 2**-31 or meter["DcFs"] != .5:
        raise ValueError("AC meter lost a Q31 code")
    run("overflow","rta_fft",dict(SamplesQ31=[2**31]*256),error=True)
    run("ambiguous","rta_fft",dict(SamplesQ31=[0]*256,Samples=[0]*256),error=True)
    (args.out/"summary.json").write_text(json.dumps(results,indent=2))
    print("PRECISION_PASS",len(results),"pairs and RTA",max(results.values()),"LSB")


if __name__=="__main__":
    main()
