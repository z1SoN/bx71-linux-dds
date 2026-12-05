"""复验数字回环实机回包，拒绝 SIM、后端缺失、截断、缺点、不同步或隐式回退。"""
import argparse
import json
import math
from pathlib import Path

import numpy as np

from test_precision import check_pair, stimuli, unpack


def expect(ok, message):
    if not ok:
        raise ValueError(message)


def matrix(record, length, acquisition):
    expect(record["Backend"]=="PL" and record["Passes"]==2, "Expected two hardware passes")
    curves = {v["Path"]:v["Points"] for v in record["Traces"]}
    expect(set(curves)=={"H11","H21","H12","H22"}, "Incomplete matrix")
    errors = []
    for key, gain in {"H11":1., "H21":.125, "H12":.0625, "H22":.5}.items():
        points = curves[key]
        expect(len(points)==length, f"{key} has {len(points)} points")
        for i,p in enumerate(points):
            other = curves["H1"+key[2]][i]
            expect(p.get("Acquisition","PCM")==acquisition, "Wrong acquisition path")
            expect(p["Settled"] and p["Attempts"]==1, "Unexpected retry")
            expect(p["FirstTick"]==other["FirstTick"] and p["LastTick"]==other["LastTick"],
                   "Separate timebases for paired results")
            expect(p["LastTick"]-p["FirstTick"]==p["ReadingSamples"]-1, "Inconsistent record duration")
            phase = 0. if key[1]==key[2] else -2880*p["FrequencyHz"]/p["SampleRateHz"]
            errors.append([abs(p["GainDb"]-20*math.log10(gain)),
                           abs(math.remainder(p["PhaseDeg"]-phase,360))])
    worst = np.max(errors,axis=0)
    expect(worst[0]<.001 and worst[1]<.001,f"Matrix error {worst}")
    return dict(max_dB=float(worst[0]),max_deg=float(worst[1]),mode=acquisition)


def verify(folder,tag):
    def read(name):
        return json.loads((folder/(tag+"-"+name+".json")).read_bytes())

    caps=read("caps")
    expect(not caps["SimulatedHardware"] and caps["PlVersion"]=="5.2.0" and caps["EngineVersion"]=="5.2.0",
           "Requires an actual V5 board")
    expect(caps["ProtocolVersion"]==3 and caps["Capabilities"]["BoardMeters"],"Wrong measurement engine")
    for name in ("ToneWindows","TonePlan","MonitorHalfband","Tpdf32"):
        expect(caps["Capabilities"][name],name)
    expect(read("status")["External"] is False,"Requires internal digital fixture")
    report={"fft":{},"matrix":{}}
    for name,codes in stimuli():
        key="precise" if name=="pair-4096-1" else name
        report["fft"][key]=check_pair(read(key),codes)
    for name in ("precise","compare"):
        codes=dict(stimuli())["pair-4096-1"]
        frame=read(name)
        report["fft"][name]=check_pair(frame,codes)
        for channel in frame["Spectra"]:
            expect(abs(unpack(channel["SpectrumDbfsBase64"])[1024]+186.63859731166835)<1e-6,
                   "Weak tone hidden by display floor")
            if name=="compare":
                expect(channel["Comparison"]["Backend"]=="CPU-FP32" and
                       unpack(channel["Comparison"]["SpectrumLinearBase64"])[1024]==0,
                       "Same-record comparison failed")
    for name,mode,n in [("step","WindowIntegrals",7),("rawstep","PCM",7),
                        ("sweep","TonePlan",35),("single","WindowIntegrals",35),
                        ("average","TonePlan",7),("avpcm","PCM",7)]:
        report["matrix"][name]=matrix(read(name),n,mode)
    for mode in ("tf","log"):
        data=read(mode)
        expect(data["Backend"]=="PL" and data["SpectrumBackend"]=="CPU-FP64" and data["DelaySamples"]==8,
               f"{mode} delay or precision")
        worst=max(abs(p["GainDb"]-20*math.log10(.5)) for p in data["Points"])
        expect(worst<.15,f"{mode} level error {worst}")
        report[mode+"_max_dB"]=worst
    monitor=read("monitor")
    expect(monitor["MonitorPrefilter"]=="Halfband31" and monitor["SampleRateHz"]==25000000,
           "Monitor filter not enabled")
    for ch,spec in enumerate(monitor["Spectra"]):
        expect(abs(spec["PeakHz"]-(ch+1)*781250)<100, "Unexpected monitor peak")
        expect(spec["Comparison"]["Backend"]=="CPU-FP32" and spec["Meters"]["RmsFs"]>0, "Monitor backend or meters")
    marker=read("marker")
    for ch,goal in enumerate([1000123,1562500]):
        spec=marker["Spectra"][ch]
        expect(spec["PeakRefined"] and abs(spec["PeakHz"]-goal)<1, "Off-bin marker")
        x=unpack(marker["ChannelsFsBase64"][ch])
        expect(abs(spec["Meters"]["RmsFs"]-np.sqrt(np.mean(x*x)))<1e-12,"Waveform and meter disagree")
    dc=read("dc-lsb")["Spectra"]
    expect(dc[0]["Meters"]["AcRmsFs"]==2**-31 and dc[1]["Meters"]["PeakFs"]==2**-31,"Lost a Q31 code")
    last=read("cal")["Points"][-1]
    expect(abs(last["GainDb"]-20*math.log10(.5))<.001 and abs(last["PhaseDeg"]-9)<.001,"Calibration")
    report["marker_hz"]=marker["Spectra"][0]["PeakHz"]
    return report


if __name__=="__main__":
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument("folder",type=Path)
    p.add_argument("tag")
    a=p.parse_args()
    result=verify(a.folder,a.tag)
    (a.folder/(a.tag+"-verification.json")).write_text(json.dumps(result,indent=2))
    print("BOARD_HARDWARE_PASS",max(result["fft"].values()),"LSB",result["matrix"])
