"""Exercise 2x2 physical-port selection through actual rf_measure and replay board JSON."""
from pathlib import Path
import argparse,json,math,socket,subprocess,time,struct,base64

def requests():
    yield "start","io_status",{}
    for mode in ('log','stepped','transfer'):
        body=dict(Mode=mode,Dut='matrix',Points=9,StartHz=1000000,StopHz=25000000)
        if mode=='stepped':body.update(SettlingAlgorithm='flat',SettlingPoints=3,Harmonics=5)
        yield mode,'rf_measure',dict(body,Routing={'Matrix':True})
        yield mode+'-reverse','rf_measure',dict(body,Routing=dict(Output=1,Reference=2,Response=1))
        for out,ref in [(1,1),(2,2)]:
            yield mode+str(out),'rf_measure',dict(body,Routing=dict(Output=out,Reference=ref,Response=3-ref))
    yield 'pair','rf_measure',dict(Mode='stepped',Dut='matrix',Points=5,StartHz=1000000,StopHz=25000000,Routing=dict(Output=2,Reference=0,Response=0),SettlingAlgorithm='average')
    yield 'end','io_status',{}
    yield 'cfg','io_set',dict(Outputs=[dict(Channel=1,Enabled=False),dict(Channel=2,Enabled=True,FrequencyHz=1562500,WaveType=0,Gain=.25,OffsetFs=0)])
    yield 'trigger','io_sequence',dict(Kind='live',Samples=1024,Divisor=1,RisingEdge=True,TriggerChannel=2)
    yield 'tone','io_set',dict(Sync=True,SampleRateHz=50000000,Outputs=[dict(Channel=1,FrequencyHz=1000123,Gain=.8,Enabled=True)])
    for flag in (False,True):
        yield 'peak'+str(int(flag)),'dds_capture',dict(Channel=1,Overlay=True,Samples=4096,BenchSpectrum=True,Window='Hann',RefinePeak=flag,TriggerData=True,Averages=1)
    yield 'restore','io_set',dict(Outputs=[dict(Channel=1,Enabled=True,FrequencyHz=100000),dict(Channel=2,Enabled=False,FrequencyHz=200000,Gain=.5)])
def check(root):
    def read(k):return json.loads((root/('route-'+k+'.json')).read_bytes())
    for k in ('Inputs','Outputs','SampleRateHz'):assert read('start')[k]==read('end')[k]
    xy=struct.unpack('<2048i',base64.b64decode(read('trigger')['RawQ31Base64']))
    assert not any(xy[::2]) and 0<=xy[1]<xy[3]
    report={}
    for mode in ('log','stepped','transfer','pair'):
        if mode!='pair':
            reverse=read(mode+'-reverse')['Points']
            assert max(abs(p['GainDb']-20*math.log10(8)) for p in reverse)<.1
            assert max(abs(p['UnwrappedPhaseDeg']-2880*p['FrequencyHz']/p['SampleRateHz']) for p in reverse)<.65
        m=read(mode)
        curves={t['Path']:t for t in m['Traces']}
        assert m['Passes']==(1 if mode=='pair' else 2)
        assert set(curves)==({'H12','H22'} if mode=='pair' else {'H11','H21','H12','H22'})
        for idx,col in enumerate((2,) if mode=='pair' else (1,2)):
            a,b=[curves['H'+str(i)+str(col)] for i in (1,2)]
            for left,right in zip(a['Points'] if mode in ('stepped','pair') else a['Bands'],b['Points'] if mode in ('stepped','pair') else b['Bands']):
                assert (left['FirstTick'],left['LastTick'])==(right['FirstTick'],right['LastTick'])
        for name,t in curves.items():
            assert len(t['Points'])==(5 if mode=='pair' else 9)
            expected={'H11':1,'H12':.0625,'H21':.125,'H22':.5}[name]
            row=t['Points']
            eg=max(abs(p['GainDb']-20*math.log10(expected)) for p in row)
            ep=max(abs(p['UnwrappedPhaseDeg']+(2880 if name in ('H12','H21') else 0)*p['FrequencyHz']/p['SampleRateHz']) for p in row)
            print(mode,name,round(eg,6),round(ep,5),flush=True)
            report[mode+'-'+name]=dict(max_db=eg,max_deg=ep)
            if mode=='stepped':
                assert row[0]['Readings']==3 and row[0]['Settled'] and len(row[0]['Harmonics'])==4
                assert row[-1]['Harmonics']==[]
            if mode!='pair' and name[1]!=name[2]:
                u=read(mode+name[2])
                assert u['Passes']==1 and len(u['Traces'])==1
                assert max(abs(p['GainDb']-20*math.log10(.125)) for p in u['Points'])<.1
                assert max(abs(p['UnwrappedPhaseDeg']+2880*p['FrequencyHz']/p['SampleRateHz']) for p in u['Points'])<.65
    assert all(r['max_db']<.10 and r['max_deg']<.65 for r in report.values())
    old,new=read('peak0'),read('peak1')
    errors=[abs(d['PeakHz']-1000123) for d in [old,new]]
    print('Non-bin error, Hz',errors)
    assert new.get('PeakRefined') and errors[1]<.2 and errors[1]<errors[0]
    assert len(base64.b64decode(new['TriggerQ31']))==4096*4
    assert new['FirstSample']==new['Peer']['FirstSample']
    report['marker_error_hz']=errors
    (root/'routing-results.json').write_text(json.dumps(report,indent=2))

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
            with socket.create_connection(('127.0.0.1',port),timeout=60) as sock:
                for key,op,body in requests():
                    reply=local_rpc(sock,op,body)
                    (args.root/('route-'+key+'.json')).write_text(json.dumps(reply))
        finally:child.terminate();child.wait()
    check(args.root)
