"""Same 2x2 records for the desktop daemon and the board's dedicated Unix socket."""
import argparse
import base64
import json
import math
import os
from pathlib import Path
import socket
import struct
import subprocess
import time


# 场景名、GEN、OUT1 TPDF、OUT2 TPDF。关 GEN 时故意保留非零增益和偏置以检测泄漏。
DITHER_CASES = [
    ("off", True, False, False), ("one", True, True, False),
    ("two", True, False, True), ("both", True, True, True),
    ("idle1", False, True, False), ("idle2", False, False, True),
    ("idle", False, True, True), ("quiet", False, False, False),
]


def requests():
    def out(ch, hz, gain, phase):
        return dict(Channel=ch, Enabled=True, FrequencyHz=hz, Gain=gain, PhaseDeg=phase,
                    WaveType=0, OffsetFs=0)
    yield "initial", "io_status", {}
    yield "pair", "io_set", dict(Sync=True, SampleRateHz=50000000,
          Outputs=[out(1,781250,.75,0),out(2,781250,.25,90)])
    yield "quadrature", "io_record", dict(Samples=1024)
    yield "independent", "io_set", dict(Outputs=[dict(out(2,1562500,.375,60), OffsetFs=-.125)],
          Inputs=[dict(Channel=1, Gain=.5, OffsetFs=.03125),dict(Channel=2,Gain=1.5,OffsetFs=.0625)])
    yield "two_tones", "io_capture", dict(Samples=1024)
    for ch in [1,2]:
        yield "monitor"+str(ch), "dds_capture", dict(Channel=ch, Samples=2048,
              Window="Hann", BenchSpectrum=True, MonitorPath=True, Coupling="DC", Averages=3)
    yield "monitor_again", "dds_capture", dict(Channel=1, Samples=2048, Window="Hann",
          BenchSpectrum=True, MonitorPath=True, Coupling="DC", Averages=3)
    yield "route", "io_set", dict(Inputs=[dict(Channel=1, Source=2),dict(Channel=2,Enabled=False)])
    yield "routed", "io_capture", dict(Samples=512)
    yield "mute", "io_set", dict(Outputs=[dict(Channel=2,Enabled=False)],
          Inputs=[dict(Channel=1,Source=1,Gain=1,OffsetFs=0),dict(Channel=2,Enabled=True,Gain=1,OffsetFs=0)])
    yield "muted", "io_capture", dict(Samples=512)
    yield "only2", "io_set", dict(Outputs=[dict(Channel=1,Enabled=False),
          dict(Channel=2,WaveType=1,Enabled=True,FrequencyHz=3125000,Gain=.5,OffsetFs=0)])
    yield "square", "io_capture", dict(Samples=512)
    yield "low", "io_set", dict(Sync=True,SampleRateHz=1000000,
          Outputs=[out(1,125000,.75,0),out(2,125000,.375,-90)])
    yield "decimated", "io_capture", dict(Samples=1024)
    for key, enabled, first, second in DITHER_CASES:
        yield "tpdf_"+key, "io_set", dict(SampleRateHz=50000000, Outputs=[
            dict(out(i,781250,0 if enabled else .75,0),Dither=flag,Enabled=enabled,
                 OffsetFs=0 if enabled else .125) for i,flag in enumerate((first,second),1)])
        yield "codes_"+key, "io_record", dict(Samples=16384)
    # 通道关断不能清空底下的 GEN 和 TPDF 设定，还要允许重新打开时直接恢复。
    for name,patch in [
        ("closed",dict(OutputEnabled=False, Enabled=True, Dither=True, Gain=.75, OffsetFs=.125)),
        ("armed",dict(Enabled=False)), ("reopen",dict(OutputEnabled=True))]:
        yield name,"io_set",dict(Outputs=[dict(Channel=1,**patch)])
        yield name+"_raw","io_record",dict(Samples=4096)
    yield "tpdf_reset", "io_set",dict(Outputs=[dict(Channel=i,Dither=False) for i in (1,2)])
    yield "finish", "io_set", dict(SampleRateHz=50000000,Sync=True,
          Outputs=[out(1,100000,.8,0),dict(out(2,200000,.5,0),Enabled=False)])


def floats(encoded, typ='d'):
    b=base64.b64decode(encoded,validate=True)
    return struct.unpack('<'+str(len(b)//struct.calcsize(typ))+typ,b)


def validate(folder):
    def read(name):
        return json.loads((folder/('io-'+name+'.json')).read_bytes())
    def capture(name):
        d=read(name)
        v=floats(d['RawQ31Base64'],'i')
        assert len(v)==d['SampleCount']*2
        x,y=[[a/2**31 for a in v[k::2]] for k in range(2)]
        for info,values in zip(d['Inputs'],d['ChannelsFsBase64']):
            decoded=floats(values)
            assert len(decoded)==len(x)
            assert max(abs(b-(a*info['Gain']+info['OffsetFs'] if info['Enabled'] else 0))
                       for a,b in zip((x,y)[info['Source']-1],decoded)) < 1e-12
        return x,y
    def fit(x,period):
        # All fixtures are coherent. Fit I/Q independently of the initial capture phase.
        dc=math.fsum(x)/len(x)
        w=2*math.pi/period
        a=2*math.fsum(v*math.sin(w*i) for i,v in enumerate(x))/len(x)
        b=2*math.fsum(v*math.cos(w*i) for i,v in enumerate(x))/len(x)
        rms=math.sqrt(math.fsum((v-dc-a*math.sin(w*i)-b*math.cos(w*i))**2
                          for i,v in enumerate(x))/len(x))
        return math.hypot(a,b),math.degrees(math.atan2(b,a)),dc,rms
    result={}
    shot=read('quadrature')
    assert shot['RecordMode']=='Armed' and shot['FirstSample']==0 and shot['SkippedSamples']==0
    for key,period,gain,angle in [('quadrature',64,.25,90),('decimated',8,.375,-90)]:
        x,y=capture(key)
        h,k=fit(x,period),fit(y,period)
        delta=math.remainder(k[1]-h[1],360)
        assert abs(delta-angle)<.001, (key,h,k)
        assert abs(h[0]-.75)<.002 and abs(k[0]-gain)<.002, (key,h,k)
        if key=='quadrature':
            assert h[3]<1e-8 and k[3]<1e-8 and abs(h[2])<1e-8
        result[key]=dict(amp1=h[0],amp2=k[0],phase_deg=delta,residual1_fs=h[3],residual2_fs=k[3])
    x,y=capture('two_tones')
    a,b=fit(x,64),fit(y,32)
    assert abs(a[0]-.75)<1e-7 and abs(b[0]-.375)<1e-7 and abs(b[2]+.125)<1e-7
    assert read("pair")['Outputs'][0]==read('independent')['Outputs'][0]
    for i,hz in enumerate([781250,1562500],1):
        d=read("monitor"+str(i))
        assert d['NativeQ31'] and d['Channel']==i and abs(d['PeakHz']-hz)<1
        assert d['AverageCount']==1 and len(floats(d['MonitorFsBase64']))==2048
        rms=math.sqrt(math.fsum(v*v for v in floats(d['MonitorFsBase64']))/2048)
        assert abs(rms-d['RmsFs'])<1e-10
        result['monitor'+str(i)]=dict(peak=d['PeakHz'],rms=rms)
    assert read('monitor_again')['AverageCount']==2
    capture('routed')
    assert read('routed')['Inputs'][0]['Source']==2 and not read('routed')['Inputs'][1]['Enabled']
    x,y=capture('muted')
    assert abs(fit(x,64)[0]-.75)<1e-7 and not any(y)
    x,y=capture('square')
    assert not any(x) and min(y)==-.5 and max(y)==.5 and len(set(y))==2
    assert read('decimated')['Decimation']==50
    for key, enabled, first, second in DITHER_CASES:
        flags=(first,second)
        outputs=read("tpdf_"+key)["Outputs"]
        assert tuple(o["Dither"] for o in outputs)==flags
        assert all(o["Enabled"]==enabled for o in outputs)
        raw=floats(read("codes_"+key)["RawQ31Base64"],"i")
        assert len(raw)==32768
        lanes=[raw[i::2] for i in (0,1)]
        for lane,on in zip(lanes,flags):
            if not on: assert not any(lane)
            else:
                assert set(lane)=={-1,0,1}
                assert abs(sum(lane)/len(lane)) < .025
                assert .22 < sum(x*x for x in lane)/len(lane) < .28
        if all(flags):
            assert abs(sum(a*b for a,b in zip(*lanes))/len(lanes[0])) < .015
    for name in ("closed","armed","reopen"):
        o=read(name)["Outputs"][0]
        assert o['OutputEnabled']==(name=='reopen') and o['Enabled']==(name=='closed') and o['Dither']
        assert o["Gain"]==.75 and o["OffsetFs"]==.125
        raw=floats(read(name+"_raw")['RawQ31Base64'],'i')
        assert set(raw[::2])==({-1,0,1} if name=="reopen" else {0})
    print(json.dumps(result,indent=2))
    (folder/'duplex-results.json').write_text(json.dumps(result,indent=2)+'\n')


def host(exe,folder):
    from test_linux_stack import local_rpc
    with socket.socket() as s:
        s.bind(('127.0.0.1',0))
        port=s.getsockname()[1]
    child=subprocess.Popen([str(exe),'--mode','sim','--tcp',str(port)])
    try:
        time.sleep(.4)
        with socket.create_connection(('127.0.0.1',port),timeout=12) as s:
            for name,op,args in requests():
                reply=local_rpc(s,op,args)
                (folder/('io-'+name+'.json')).write_text(json.dumps(reply))
            # 连续发生器和采集带宽独立。拒绝越界时保持两路配置不变。
            local_rpc(s,'io_capture',dict(Samples=256,BandwidthHz=20000))
            before=local_rpc(s,'io_set',dict(Outputs=[dict(Channel=i,FrequencyHz=25e6) for i in (1,2)]))
            assert before['SampleRateHz']==80000 and all(o['FrequencyHz']==25e6 for o in before['Outputs'])
            for invalid in [dict(Outputs=[dict(Channel=2,FrequencyHz=25000001)]),dict(Outputs=[dict(Channel=2,OutputEnabled=0)]),dict(Outputs=[dict(Channel=1,Dither="false")]),dict(Inputs=[dict(Channel=0)]),dict(Outputs=[dict(Channel=1,Gain=.4),dict(Channel=2,Gain=2)]),
                            dict(Inputs=[dict(Channel=2,Gain=17)]),dict(Outputs=[dict(Channel=2),dict(Channel=2)])]:
                try: local_rpc(s,'io_set',invalid)
                except Exception: pass
                else: raise AssertionError(invalid)
                assert local_rpc(s,'io_status',{})==before
    finally:
        child.terminate()
        child.wait()


if __name__=='__main__':
    ap=argparse.ArgumentParser(description=__doc__)
    ap.add_argument("folder",type=Path)
    ap.add_argument("--sim",type=Path)
    args=ap.parse_args()
    if args.sim:
        args.folder.mkdir(exist_ok=True,parents=True)
        host(args.sim,args.folder)
    validate(args.folder)
