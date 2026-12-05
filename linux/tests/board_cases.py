"""生成实板数字回环用的原始 RPC 请求。仅写本机文件，不上板，不改任何输出。"""
import numpy as np
import argparse
import json
from pathlib import Path

from test_precision import request, stimuli


def cases():
    matrix=dict(Mode="stepped",Dut="matrix",Routing=dict(Matrix=True),Points=7,StartHz=1e6,
                StopHz=2e6,ReadingSamples=4096,SettlingAlgorithm="flat",SettlingPoints=3)
    yield "caps","capabilities",{}
    yield "status","io_status",{}
    yield "tone","io_sequence",dict(Kind="tone",Divisor=2,Samples=1024,FrequencyHz=1562500,Gain=.5)
    yield "step","rf_measure",matrix
    yield "tf","rf_measure",dict(Mode="transfer",Dut="delay8",WelchFrames=7,Points=9)
    yield "rawstep","rf_measure",dict(matrix,ForcePcm=True)
    for name,algorithm,n in (("sweep","none",35),("average","average",7)):
        plan=dict(matrix,SettlingAlgorithm=algorithm,Points=n)
        yield name,"rf_measure",plan
        # 35 点刻意跨过硬件 32 点队列边界。逐点与原码两种控制分开验证。
        if name=="sweep":yield "single","rf_measure",dict(plan,SingleStep=True)
        else:yield "avpcm","rf_measure",dict(plan,ForcePcm=True)
    yield "log","rf_measure",dict(matrix,Mode="log",Points=5,Dut="delay8",Routing=dict(Reference=1,Response=2))
    for key,pcm in stimuli():
        name = "precise" if key=="pair-4096-1" else key
        yield name,"io_sequence",request(pcm,"Precise")
        if name=="precise":yield "compare","io_sequence",request(pcm,"Compare")
    yield "monitor-set","io_set",dict(SampleRateHz=25_000_000,Outputs=[
        dict(Channel=1,FrequencyHz=781250,Gain=.5,Enabled=True),
        dict(Channel=2,FrequencyHz=1562500,Gain=.25,Enabled=True)])
    yield "monitor","io_capture",dict(Samples=1024,Window="Hann",BenchSpectrum=True,Precision="Compare")
    sweep=dict(matrix,Points=201,StopHz=25e6,ReadingSamples=16384)
    yield "full","rf_measure",sweep
    yield "plan201","rf_measure",dict(sweep,SettlingAlgorithm="none")
    yield "frf","rf_measure",dict(Mode="transfer",Dut="matrix",Routing=dict(Matrix=True),Points=81,WelchFrames=7)
    yield "sweep-log","rf_measure",dict(Mode="log",Dut="matrix",Routing=dict(Matrix=True),Points=41)
    yield "small","rf_measure",matrix
    # 两个通道使用不同的波形，避免把复制 CH1 的错误当作通过。
    dc = 2**30 + np.tile([1, -1], 128)
    req = request(dc, "Precise")
    req["Waveforms"].append((np.tile([0, 1, 0, -1], 64) / 2**31).tolist())
    yield "dc-lsb", "io_sequence", req
    yield "marker-set", "io_set", dict(Sync=True, SampleRateHz=50000000, Outputs=[
        dict(Channel=1, FrequencyHz=1000123, Gain=.8, Enabled=True),
        dict(Channel=2, FrequencyHz=1562500, Gain=.25, Enabled=True)])
    yield "marker", "io_capture", dict(Samples=4096, BenchSpectrum=True, Window="Hann", Precision="Precise")
    yield "cal-set", "io_set", dict(Inputs=[dict(Channel=2, Gain=.5, DelayNs=1)])
    yield "cal", "rf_measure", dict(Mode="stepped", Dut="direct", StartHz=1e6, StopHz=25e6,
                                   Points=5, ApplyCalibration=True)
    yield "cal-reset", "io_set", dict(Inputs=[dict(Channel=2, Gain=1, DelayNs=0)])



if __name__=="__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory",type=Path)
    out=parser.parse_args().directory
    out.mkdir(exist_ok=False,parents=True)
    for name,op,body in cases():
        (out/name).write_bytes((op+"\n"+json.dumps(body,separators=(",",":"))).encode("ascii"))
