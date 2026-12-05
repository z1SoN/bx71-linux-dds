"""比较同一台 BX71、同组请求的两轮实板 RPC 记录。时间含序列化，不含串口传输。"""
import argparse
import json
import math
import re
import statistics
from pathlib import Path


def read(folder,tag,key):
    data=json.loads((folder/f"{tag}-{key}.json").read_bytes())
    if data["Backend"]!="PL" or data["Passes"]!=2 or len(data["Traces"])!=4:
        raise ValueError("Requires a four-path PL measurement")
    return {t["Path"]: t["Points"] for t in data["Traces"]}


def elapsed(folder,tag,key):
    log=(folder/(tag+".log")).read_text(encoding="utf8")
    if "COMPLETE" not in log or "RESTORED" not in log:
        raise ValueError("Incomplete trial or missing recovery")
    times=[float(v) for v in re.findall(r"^"+re.escape(key)+r" \d+ ([.\d]+) OK$",log,re.M)]
    if len(times)<3:
        raise ValueError("Expected at least three successful runs per condition")
    return times


def verify(folder,baseline,candidate):
    summary={}
    for key,n in [("full",201),("plan201",201),("frf",81),("sweep-log",41),("small",7)]:
        a,b=[read(folder,tag,key) for tag in (baseline,candidate)]
        if set(a)!=set(b) or len(a)!=4:
            raise ValueError("Matrix path changed")
        maxima=dict(gain_db=0.,phase_deg=0.)
        worst=dict(gain_db=0.,phase_deg=0.)
        for path,rows in a.items():
            if len(rows)!=n or len(b[path])!=n:
                raise ValueError(f"{key} {path} grid length")
            gain={"H11":1,"H12":1/16,"H21":1/8,"H22":1/2}[path]
            for x,y in zip(rows,b[path]):
                f=x["FrequencyHz"]
                if y["FrequencyHz"]!=f or not all(math.isfinite(v[k]) for v in (x,y) for k in ("GainDb","PhaseDeg")):
                    raise ValueError(f"{key} {path} frequency or validity changed")
                ideal=-2880*f/y["SampleRateHz"] if path[1]!=path[2] else 0.
                for field,expected,value in [("gain_db",20*math.log10(gain),"GainDb"),("phase_deg",ideal,"PhaseDeg")]:
                    def diff(z):
                        return abs(math.remainder(z,360)) if field=="phase_deg" else abs(z)
                    maxima[field]=max(maxima[field],diff(y[value]-x[value]))
                    worst[field]=max(worst[field],diff(y[value]-expected))
                if key in ("full","small","plan201"):
                    method="TonePlan" if key=="plan201" else "WindowIntegrals"
                    if y.get("Acquisition")!=method or not y["Settled"] or x["Attempts"]!=y["Attempts"]:
                        raise ValueError("Acquisition, settling or retry mismatch")
        before,after=[elapsed(folder,tag,key) for tag in (baseline,candidate)]
        old,new=statistics.median(before),statistics.median(after)
        summary[key]=dict(points=n*4,baseline_ms=before,candidate_ms=after,old_median_ms=old,
                          new_median_ms=new,speedup=old/new,worst_vs_baseline=maxima,worst_vs_ideal=worst)
        print(key,f"{old:.3f} -> {new:.3f} ms",f"{old/new:.2f}x",worst)
    return summary


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder",type=Path)
    p.add_argument("baseline")
    p.add_argument("candidate")
    args=p.parse_args()
    result=verify(args.folder,args.baseline,args.candidate)
    (args.folder/(args.candidate+"-performance.json")).write_text(json.dumps(result,indent=2))
    # 采用已有矩阵测试的门限。另保留对旧版的逐点差异，避免把旧版当理想真值。
    for key,row in result.items():
        limits=(.1,.65) if key in ("frf","sweep-log") else (.001,.001)
        if row["worst_vs_ideal"]["gain_db"]>limits[0] or row["worst_vs_ideal"]["phase_deg"]>limits[1]:
            raise ValueError(key+" failed analytic matrix limits")
