#include "signal.hpp"

namespace {
J drive(const Wave &l,const Wave &r,bool left,bool right) {
    return {{"Left",packed(l)},{"Right",packed(r)},{"LeftEnabled",left},{"RightEnabled",right}};
}
double peak(const Wave &x) {
    double p=0;
    for (double v:x) p=std::max(p,std::abs(v));
    return p;
}
int delay(const Wave &ref,const Wave &record) {
    if (ref.empty() || record.empty()) throw std::invalid_argument("Empty alignment input");
    size_t n=1;
    while (n<ref.size()+record.size()-1) n*=2;
    std::vector<std::complex<double>> a(n),b(n);
    std::copy(ref.begin(),ref.end(),a.begin()); std::copy(record.begin(),record.end(),b.begin());
    fw_fft(a,false); fw_fft(b,false);
    for (size_t k=0;k<n;k++) b[k]*=std::conj(a[k]);
    fw_fft(b,true);
    double best=0; int lag=0;
    for (int i=int(record.size())-1;i>-int(ref.size());i--) {
        double mag=std::abs(b[i<0?int(n)+i:i].real());
        if (mag>best) {best=mag;lag=i;}
    }
    if (!best) throw std::invalid_argument("Silent signals have no identifiable delay");
    return lag;
}
}

J fw_prepare(const J &r) {
    const J &cfg=r.at("Config"), &channels=cfg.at("Channels");
    int os=checked_rate(r.at("OutputRate")), is=checked_rate(r.at("InputRate"));
    bool left=r.at("OutputCh1"),right=r.at("OutputCh2"),track=channels.at("TrackFirst");
    if (!left && !right) throw std::invalid_argument("Enable at least one sweep output");
    if (cfg.at("ChirpType")==2) fast_plan(cfg,std::min(is,os));
    else if (cfg.at("StopFrequencyHz").get<double>()>.47*std::min(is,os)) throw std::invalid_argument("Sweep stop exceeds capture passband");
    double db=cfg.at("LevelDbfs"), dc=channels.at("DcCh1");
    double db2=track?db:channels.at("LevelCh2Dbfs").get<double>(),dc2=track?dc:channels.at("DcCh2").get<double>();
    auto generate=[&](double level,double offset) {
        Wave w=excitation(cfg,os,level);
        for (double &v:w) {
            v+=offset;
            if (!(std::abs(v)<=1.00000001)) throw std::invalid_argument("Sweep level, EQ and DC exceed full scale");
        }
        return w;
    };
    bool mono=left && right && db==db2 && dc==dc2;
    Wave l=left?generate(db,dc):Wave{},rr=right?(mono?l:generate(db2,dc2)):Wave{};
    if (!left) l.resize(rr.size());
    if (!right) rr.resize(l.size());
    J result={{"MonoExport",false},{"SharedReference",false},{"VirtualSyncReference",nullptr},{"VirtualReferencePeak",nullptr}};
    if (r.value("ExportWav",false)) {
        result["Reference"]=drive(l,rr,left,right);
        if (cfg.at("Pilot").at("Enabled").get<bool>()) {
            if (left) l=pilot_generate(l,os,cfg.at("Pilot"));
            if (right) rr=mono?l:pilot_generate(rr,os,cfg.at("Pilot"));
            if (!left) l.assign(rr.size(),0);
            if (!right) rr.assign(l.size(),0);
        }
        result["MonoExport"]=mono;
    } else {
        if (os==is) result["Reference"]=drive(l,rr,left,right);
        else result["Reference"]=drive(rate_convert(l,os,is),rate_convert(rr,os,is),left,right);
        result["SharedReference"]=mono || !left || !right;
        if (r.contains("OutputEq") && !r.at("OutputEq").is_null()) {
            double dry=std::max(peak(l),peak(rr));
            l.resize(l.size()+2047); rr.resize(rr.size()+2047);
            path_eq(l,rr,os,r.at("OutputEq"));
            if (r.value("CheckVirtualSync",false)) {
                result["VirtualReferencePeak"]=dry;
                result["VirtualSyncReference"]=packed(rate_convert(left?l:rr,os,is));
            }
        }
    }
    result["Output"]=drive(l,rr,left,right);
    return result;
}

J fw_window(const J &r) {
    Wave l=wave(r.at("Left")),rr=wave(r.at("Right"));
    int rate=checked_rate(r.at("SampleRate"));
    if (l.size()!=rr.size()) throw std::invalid_argument("Different capture lengths");
    path_eq(l,rr,rate,r.value("InputEq",J(nullptr)));
    path_filters(l,rate,r.at("Filter"),false); path_filters(rr,rate,r.at("Filter"),true);
    int start=0;
    bool sync=r.value("CheckVirtualSync",false) && !r.at("SyncReference").is_null();
    J measured=nullptr;
    if (!r.at("StartSample").is_null()) start=r.at("StartSample");
    else if (sync) {
        Wave captured=wave(r.at("SyncReference"));
        Wave expected=wave(r.at(r.at("VirtualSyncReference").is_null()?"LeftReference":"VirtualSyncReference"));
        if (expected.size()<64 || expected.size()>captured.size()) throw std::invalid_argument("Incomplete synchronous capture");
        auto found=std::search(captured.begin(),captured.end(),expected.begin(),expected.begin()+64);
        if (size_t(captured.end()-found)<expected.size() || !std::equal(expected.begin(),expected.end(),found))
            throw std::invalid_argument("Synchronous reference does not match capture");
        start=int(found-captured.begin());
    } else if (r.at("SharedReference").get<bool>() && !r.at("SyncReference").is_null() && wave(r.at("SyncReference")).size()==l.size()) {
        measured=r.at("SyncReference");
        return {{"Left",packed(l)},{"Right",packed(rr)},{"MeasuredReference",std::move(measured)},{"Synchronous",true}};
    } else {
        bool right=r.at("SelectedRight");
        Wave ref=wave(r.at(right?"RightReference":"LeftReference"));
        start=std::max(0,delay(ref,right?rr:l)-rate/100);
        if (l.size()-size_t(start)<ref.size()) start=0;
    }
    int64_t end=r.at("SampleCount").is_null()?int64_t(l.size()):int64_t(start)+r.at("SampleCount").get<int>();
    if (start<0 || end<start || end>int64_t(l.size())) throw std::invalid_argument("Capture window outside recording");
    if (start || size_t(end)!=l.size()) {
        l.resize(size_t(end)); rr.resize(size_t(end)); l.erase(l.begin(),l.begin()+start); rr.erase(rr.begin(),rr.begin()+start);
    }
    return {{"Left",packed(l)},{"Right",packed(rr)},{"MeasuredReference",nullptr},{"Synchronous",sync}};
}
