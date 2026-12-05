"""双路监视、有限记录与 测量回归。可离线复查板端 JSON。"""
from pathlib import Path
import argparse,base64,json,math,socket,struct,subprocess,time

def requests():
    yield 'cfg','io_set',dict(Sync=True,SampleRateHz=50000000,
        Outputs=[dict(Channel=1,Enabled=True,FrequencyHz=781250,Gain=.5,WaveType=0,PhaseDeg=0,OffsetFs=0),
                 dict(Channel=2,Enabled=True,FrequencyHz=1562500,Gain=.25,WaveType=0,PhaseDeg=30,OffsetFs=0)],
        Inputs=[dict(Channel=1,Source=1,Enabled=True,Gain=1,OffsetFs=0,DelayNs=0),
                dict(Channel=2,Source=2,Enabled=True,Gain=1,OffsetFs=0,DelayNs=0)])
    for n in range(2):
        yield 'overlay'+str(n),'dds_capture',dict(Samples=1024,Channel=1,Overlay=True,BenchSpectrum=True,Window='Hann',
            Channels=[{'Averages':3},{'Averages':1}])
    for k,div in [('edge',2),('live',1)]:
        yield k,'io_sequence',dict(Kind='live',Samples=1024,Divisor=div,RisingEdge=k=='edge')
    yield 'tone','io_sequence',dict(Kind='tone',FrequencyHz=1562500,Gain=.625,Divisor=1,Samples=4096,SettlingMs=1.25)
    yield 'prbs','io_sequence',dict(Kind='prbs',Divisor=3,Samples=513)
    yield 'awg','io_sequence',dict(Kind='awg',Divisor=3,Samples=257,
        Waveforms=[[((k*3)%63-31)/64 for k in range(257)],[((k*7)%61-30)/64 for k in range(257)]])
    yield 'after','io_status',{}
    yield 'cal','io_set',dict(Inputs=[dict(Channel=2,Gain=.5,DelayNs=1)])
    yield 'calibration','rf_measure',dict(Mode='stepped',Dut='direct',StartHz=1000000,StopHz=25000000,Points=5,ApplyCalibration=True)
    yield 'restore','io_set',dict(Inputs=[dict(Channel=2,Gain=1,DelayNs=0)],
        Outputs=[dict(Channel=1,FrequencyHz=100000,Gain=.8),dict(Channel=2,FrequencyHz=200000,Gain=.5,Enabled=False,PhaseDeg=0)])

def check_live_periods(frame, divisor):
    # 激励频率来自 requests() 的两路设置。用相邻同向过零的距离验收原始码，
    # 不能只看 RMS 或元数据。选用整周期，边沿最多因量化前后移动一个点。
    rate = 100_000_000 / divisor
    assert frame['TimebaseHz'] == 100_000_000 and frame['SampleRateHz'] == rate
    assert frame['Decimation'] == divisor
    raw = base64.b64decode(frame['RawQ31Base64'], validate=True)
    assert len(raw) == frame['SampleCount'] * 8
    periods = []
    for lane, pcm in enumerate(zip(*struct.iter_unpack('<ii', raw))):
        edges = [i for i in range(1, len(pcm)) if pcm[i-1] < 0 <= pcm[i]]
        expected = rate / (781250, 1562500)[lane]
        assert len(edges) >= 3, (lane, edges)
        span = edges[-1] - edges[0]
        assert abs(span - expected * (len(edges)-1)) <= 1, (divisor, lane, expected, edges[:4])
        periods.append(span / (len(edges)-1))
    return periods


def check_sim_trigger(sock):
    from test_linux_stack import local_rpc
    # 触发器逐拍检查符号，即使分频也要保留命中的那一对。两路的初相不同。
    before = local_rpc(sock, 'io_status', {})
    for lane in (1, 2):
        for divisor in (1, 2, 4):
            frame = local_rpc(sock, 'io_sequence', dict(Kind='live', Samples=1024,
                              Divisor=divisor, RisingEdge=True, TriggerChannel=lane))
            check_live_periods(frame, divisor)
            first = struct.unpack_from('<ii', base64.b64decode(frame['RawQ31Base64']))
            assert 0 <= first[lane-1] < 0.025 * 2**31, (lane, divisor, first)
            # live 数字回环中两个参考端等于 X、Y，所以 XI 与 YQ 是平方和，XQ=YI。
            x, y = frame['RawMeters']
            for meter, term in ((x, 'I'), (y, 'Q')):
                assert abs(meter[term] / 1024 - meter['RmsFs']**2) < 1e-12
            assert abs(x['Q'] - y['I']) < 1e-12
    assert local_rpc(sock, 'io_status', {}) == before

    # 触发失败后，监视器仍按手动速率运行，不能被记录分频覆盖。
    muted = local_rpc(sock, 'io_set', dict(Outputs=[dict(Channel=2, Enabled=False)]))
    try:
        local_rpc(sock, 'io_sequence', dict(Kind='live', Samples=1024, Divisor=7,
                                          RisingEdge=True, TriggerChannel=2))
    except AssertionError as exc:
        assert 'Trigger timeout' in str(exc), exc
    else:
        raise AssertionError('Muted trigger lane produced a record')
    assert local_rpc(sock, 'io_status', {}) == muted
    monitor = local_rpc(sock, 'io_capture', dict(Samples=1024))
    assert monitor['SampleRateHz'] == 50_000_000 and monitor['Decimation'] == 1
    local_rpc(sock, 'io_set', dict(Outputs=[dict(Channel=2, Enabled=True)]))


def check(root):
    def read(key):
        return json.loads((root/('seq-'+key+'.json')).read_bytes())
    def decode(s,kind='d'):
        return [x[0] for x in struct.iter_unpack('<'+kind,base64.b64decode(s,validate=True))]
    a,b=read('overlay0'),read('overlay1')
    for f in (a,b):
        g=f['Peer']
        assert f['FirstSample']==g['FirstSample'] and f['StreamId']==g['StreamId']
        assert f['SampleCount']==g['SampleCount']==1024 and [f['Channel'],g['Channel']]==[1,2]
        assert abs(f['PeakHz']-781250)<1 and abs(g['PeakHz']-1562500)<1
    assert b['AverageCount']==2 and b['Peer']['AverageCount']==1
    report={'overlay_peaks':[b['PeakHz'],b['Peer']['PeakHz']]}
    for key in ['edge','live','tone','prbs','awg']:
        d=read(key)
        assert d['LastTick']-d['FirstTick']==(d['SampleCount']-1)*d['Decimation'],key
        channels=[decode(d['RawQ31Base64'],'i')[k::2] for k in range(2)]
        for ch,pcm in enumerate(channels):
            raw=d['RawMeters'][ch]
            fs=[x/2**31 for x in pcm]
            assert abs(min(fs)-raw['Min'])<1e-12 and abs(max(fs)-raw['Max'])<1e-12
            assert abs(math.fsum(fs)/len(fs)-raw['DC'])<1e-12
            assert abs(math.sqrt(math.fsum(x*x for x in fs)/len(fs))-raw['RmsFs'])<1e-12,key
        if key=='edge':assert channels[0][0]>=0 and channels[0][1]>channels[0][0]
        if key=='awg':
            expected=next(body['Waveforms'] for k,_,body in requests() if k==key)
            for ch in range(2):assert [x/2**31 for x in channels[ch]]==expected[ch]
        if key=='prbs':assert set(channels[0])=={-2**30,2**30} and channels[0]==channels[1]
        if key=='tone':
            v=d['RawMeters'][0]
            assert abs(v['I']/4096-.625**2/2)<1e-7 and abs(v['Q']/4096)<1e-7
        report[key]={'count':d['SampleCount'],'ticks':d['LastTick']-d['FirstTick'],'rms':[t['RmsFs'] for t in d['RawMeters']]}
        if key in ('edge', 'live'):
            report[key]['periods'] = check_live_periods(d, 2 if key == 'edge' else 1)
    for k in ('Inputs','Outputs','SampleRateHz'):assert read('cfg')[k]==read('after')[k]
    cal=read('calibration')
    assert cal['Unified'] and cal['Calibrated']
    assert abs(cal['Points'][-1]['GainDb']+6.0205999)<.001 and abs(cal['Points'][-1]['PhaseDeg']-9)<.001
    report['corrected_phase_deg']=cal['Points'][-1]['PhaseDeg']
    (root/'fabric-results.json').write_text(json.dumps(report,indent=2))
    print(json.dumps(report))

if __name__=='__main__':
    p=argparse.ArgumentParser()
    p.add_argument('root',type=Path)
    p.add_argument('--sim',type=Path)
    args=p.parse_args()
    if args.sim:
        from test_linux_stack import local_rpc
        args.root.mkdir(exist_ok=True,parents=True)
        with socket.socket() as s:
            s.bind(('127.0.0.1',0));port=s.getsockname()[1]
        child=subprocess.Popen([str(args.sim),'--mode','sim','--tcp',str(port)])
        try:
            time.sleep(.4)
            with socket.create_connection(('127.0.0.1',port),timeout=12) as sock:
                for key,op,body in requests():
                    reply=local_rpc(sock,op,body)
                    (args.root/('seq-'+key+'.json')).write_text(json.dumps(reply))
                    if key == 'after':
                        check_sim_trigger(sock)
        finally:child.terminate();child.wait()
    check(args.root)
