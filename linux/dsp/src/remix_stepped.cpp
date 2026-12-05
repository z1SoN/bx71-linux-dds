#include "fabric.hpp"
#include "response_math.hpp"
#include "tone_plan.hpp"
#include "interchannel_phase.hpp"
#include "remix_rf_steps.hpp"
#include <complex>
#include <limits>
#include <numeric>

namespace bx71 {

// Fit both channels to the actual reference Gram matrix. Rectangular
// integration works for fractional cycles and keeps the time grid exact.
// Coherent two-channel projection. Fit sine, cosine and a DC intercept;
// fractional cycles must not leak the fundamental into the harmonic bins.
struct ToneFit {
    double a = 0, b = 0, dc = 0;
    std::complex<double> phasor() const { return {a, b}; }
};
template <class Sample>
static ToneFit fit_tone(unsigned first, unsigned last, double w, double phase, Sample x,
                        const bx71_integrals_t *pl = nullptr, int ch = 0, double gain = 1)
{
    const double n = last - first;
    double a = std::sin(phase + first * w), b = std::cos(phase + first * w), cs = std::cos(w),
           sn = std::sin(w);
    double sa = 0, sb = 0, aa = 0, bb = 0, ab = 0, xa = 0, xb = 0, sum = 0;
    // 已有硬件积分时，两个几何级数直接得到参考向量的 Gram 矩阵。
    // 单窗不再扫 N 次正余弦。频率太低时仍由下面的行列式检查拒绝病态拟合。
    if (pl) {
        auto sum_exp = [&](int harmonic) {
            const double half = harmonic*w*.5;
            const double scale = std::abs(half)<1e-14 ? n : std::sin(n*half)/std::sin(half);
            const double center = harmonic*(phase+(.5*(first+last-1))*w);
            return scale*std::complex<double>(std::cos(center),std::sin(center));
        };
        const auto fundamental = sum_exp(1), twice = sum_exp(2);
        sa=fundamental.imag(); sb=fundamental.real();
        aa=.5*(n-twice.real()); bb=.5*(n+twice.real()); ab=.5*twice.imag();
    } else for (unsigned i = first; i < last; i++) {
        sa += a;
        sb += b;
        aa += a * a;
        bb += b * b;
        ab += a * b;
        const double t=x(i);
        sum+=t; xa+=t*a; xb+=t*b;
        double u = a * cs + b * sn;
        b = b * cs - a * sn;
        a = u;
    }
    if (pl) {
        sum = pl->sum[ch];
        xa = pl->i[ch] / gain;
        xb = pl->q[ch] / gain;
    }
    aa -= sa * sa / n;
    ab -= sa * sb / n;
    bb -= sb * sb / n;
    xa -= sum * sa / n;
    xb -= sum * sb / n;
    const double det = aa * bb - ab * ab;
    if (!(det > n * n * 1e-14)) throw std::runtime_error("Not enough independent samples for tone fit");
    ToneFit r{(bb * xa - ab * xb) / det, (aa * xb - ab * xa) / det, 0};
    r.dc = (sum - r.a * sa - r.b * sb) / n;
    return r;
}

// 快速锁相仍用于判稳、幅值和谐波。需要与 AP 工作表逐帧核对时，只替换通道相位。
static void worksheet_phase(J &point, const PairRecord &record, unsigned reference)
{
    auto phase=interchannel_phase(record.raw.data(),record.raw.size()/2,reference);
    point["PhaseDeg"]=std::isfinite(phase.degrees) ? J(phase.degrees) : J(nullptr);
}

static J routed_step(bx71_hw_t *hw, const RfBand &band, double hz, uint32_t route, const J &req,
                     const RfObserver &observer, const RfProgress &progress, double gain, unsigned n,
                     double w, uint32_t settle, J *second_response)
{
    auto &pass = *progress.pass;
    const auto algo = req.value("SettlingAlgorithm", std::string("none"));
    const J reads = req.value("SettlingPoints", J(3)), order = req.value("Harmonics", J(0));
    double tolerance = req.value("TolerancePercent", 1.);
    if ((algo != "none" && algo != "flat" && algo != "average") || !reads.is_number_integer() || reads < 1 ||
        reads > 3 || !(tolerance >= 0 && tolerance <= 100) || !order.is_number_integer() || order < 0 ||
        order > 10)
        throw std::invalid_argument("Invalid settling or harmonic settings");
    unsigned windows = algo == "none" ? 1 : reads.get<unsigned>();
    bx71_hw_caps_t caps{};
    // 请求谐波、原码观察或工作表相位时一律保留 PCM。其余情形才允许纯统计。
    const bool compact = !observer && !req.contains("PhaseEstimator") && order.get<int>()<2 &&
                         !req.value("ForcePcm",false) && !bx71_hw_get_caps(hw,&caps) &&
                         (caps.caps_flags & BX71_CAP_TONE_WINDOWS);
    // Flat 可能立即重试当前频点，不能提前切到下一频率。普通和平均模式允许整批提交。
    const bool planned=compact && progress.tones && algo!="flat" &&
                       (caps.caps_flags & BX71_CAP_TONE_PLAN) && !req.value("SingleStep",false);
    PairRecord rec(compact ? 0 : n);
    const unsigned skip = route & (BX71_RF_DELAY8_HALF | BX71_SEQ_FIXTURE) ? 8 : 0;
    auto first_valid = [&](int ch) -> unsigned {
        return (route & BX71_SEQ_FIXTURE) ? (ch==pass.output-1 ? 0 : 8) : (ch ? skip : 0);
    };
    bx71_tone_windows_t prefix{};
    for (int ch=0;ch<2;++ch) {
        const auto first=first_valid(ch);
        for (unsigned k=0;k<2;++k)
            prefix.cut[ch][k]=first+(n-first)*std::min(windows,k+1)/windows;
    }
    ToneFit fit[2];
    double phase = 0;
    unsigned attempts = 0;
    bool stable = false;
    while (!stable && attempts < 3) {
        progress.report("capture", band, n, hz);
        bx71_sequence_t seq{n,band.divisor,route|BX71_SEQ_TONE,settle,hz,gain,nullptr};
        if (compact) {
            pass.select_output(seq);
            if (planned) {
                const auto &point=progress.tones->take(hw,seq,prefix);
                rec.stats=point.total;
                prefix=point.windows;
            } else if (bx71_hw_tone_windows(hw,&seq,&rec.stats,&prefix)) {
                throw std::runtime_error(bx71_hw_last_error(hw));
            }
            checkpoint();
        } else pass.capture(rec,hw,seq);
        attempts++;
        const auto &s = rec.stats;
        phase = std::atan2(s.first_i, s.first_q);
        if (std::hypot(s.first_i, s.first_q) < gain * .9)
            throw std::runtime_error("Missing hardware I/Q sync");
        progress.report("settling", band, n, hz);
        stable = true;
        for (int ch = 0; ch < 2; ch++) {
            auto read = [&](unsigned i) { return rec.get(i, ch); };
            // Delayed paths start empty. Their missing samples contribute zero
            // to the PL sums; omit the same interval from the Gram matrix.
            const unsigned start = first_valid(ch);
            fit[ch] = fit_tone(start, n, w, phase, read, &s, ch, gain);
            if (windows <= 1) continue;
            double low = 1e10, high = 0;
            ToneFit mean{};
            for (unsigned k = 0; k < windows; k++) {
                // 全长积分减掉前缀，恢复最后一窗。中间窗只对相邻前缀作差。
                bx71_integrals_t slice{};
                if (compact) {
                    auto delta = [&](const double *v,double total) {
                        return (k+1==windows ? total : v[k])-(k ? v[k-1] : 0.);
                    };
                    slice.i[ch]=delta(prefix.i[ch],s.i[ch]);
                    slice.q[ch]=delta(prefix.q[ch],s.q[ch]);
                    slice.sum[ch]=delta(prefix.sum[ch],s.sum[ch]);
                }
                auto part = fit_tone(start + (n - start) * k / windows,
                                     start + (n - start) * (k + 1) / windows, w, phase, read,
                                     compact ? &slice : nullptr,ch,gain);
                const double amp = std::abs(part.phasor());
                low = std::min(low, amp);
                high = std::max(high, amp);
                mean.a += part.a / windows;
                mean.b += part.b / windows;
                mean.dc += part.dc / windows;
            }
            if (algo == "average") fit[ch] = mean;
            if (algo == "flat" && high - low > std::max(1e-8, high * tolerance / 100.)) stable = false;
        }
        if (!stable) settle = std::min(1000000000u, std::max(100000u, 2 * settle));
    }
    if (!stable) throw std::runtime_error("Tone did not settle within three records");
    // 同一对样本已经给出两路基波和判稳结果。仅响应、残差及谐波依赖所选通道。
    const auto a = pass.reference ? fit[pass.reference - 1].phasor() : std::complex<double>(gain, 0);
    if (std::abs(a) < 1e-8) throw std::runtime_error("Missing sweep reference");
    auto response_point = [&](int y) {
        auto b = fit[y].phasor();
        auto r = b / a;
        J pt = rec.timing();
        if (compact) pt["Acquisition"]=planned ? "TonePlan" : "WindowIntegrals";
        pt.update(J{{"FrequencyHz", hz},
                    {"SampleRateHz", band.rate},
                    {"GainDb", magnitude_db(std::abs(r))},
                    {"PhaseDeg", std::abs(b) > 1e-9 ? J(worksheet_phase_deg(phase_degrees(r))) : J(nullptr)},
                    {"Coherence", nullptr},
                    {"ReferenceLevelDbfs", magnitude_db(std::abs(a))},
                    {"ResponseLevelDbfs", magnitude_db(std::abs(b))},
                    {"ReferenceGainDb", magnitude_db(std::abs(a) / gain)},
                    {"ResponseGainDb", magnitude_db(std::abs(b) / gain)},
                    {"ReadingSamples", n},
                    {"Readings", windows},
                    {"Attempts", attempts},
                    {"CaptureSamples", attempts * n},
                    {"SettlingMs", settle / (BX71_RF_SAMPLE_RATE_HZ / 1000.0)},
                    {"RecordSeconds", n / band.rate},
                    {"Settled", true}});
        if (order >= 2 && std::abs(b) > 1e-8) {
            const bool has_harmonics = 2 * hz < band.rate * .5 - band.rate / n;
            Wave residual(has_harmonics ? n : 0);
            for (unsigned k = skip; k < residual.size(); k++) {
                const double t = phase + w * k;
                residual[k] = rec.get(k, y) - fit[y].dc - fit[y].a * std::sin(t) - fit[y].b * std::cos(t);
            }
            J harmonics = J::array();
            double power = 0;
            for (int h = 2; h <= order.get<int>() && h * hz < band.rate * .5 - band.rate / n; h++) {
                auto t = fit_tone(skip, n, w * h, phase * h, [&](unsigned k) { return residual[k]; });
                double rel = std::abs(t.phasor()) / std::abs(b);
                power += rel * rel;
                harmonics.push_back({{"Order", h}, {"Dbc", magnitude_db(rel)}});
            }
            pt["THDPercent"] = harmonics.empty() ? J(nullptr) : J(100 * std::sqrt(power));
            pt["Harmonics"] = std::move(harmonics);
        }
        return pt;
    };
    J pt = response_point(pass.response - 1);
    if (req.contains("PhaseEstimator")) worksheet_phase(pt,rec,pass.reference);
    if (second_response) *second_response = response_point(1);
    if (observer) {
        observer(rec.raw, {{"Mode", "stepped"}, {"Point", pt}, {"Response",pass.response}});
        if (second_response) observer(rec.raw, {{"Mode","stepped"},{"Point",*second_response},{"Response",2}});
    }
    return pt;
}

J remix_step(bx71_hw_t *hw, const RfBand &band, double hz, uint32_t route, const J &req,
                     const RfObserver &observer, const RfProgress &progress, J *second_response)
{
    const double gain = std::pow(10., req.value("LevelDbfs", -6.) / 20.);
    const auto samples = req.value("ReadingSamples", J(4096));
    if (!samples.is_number_integer() || samples < 256 || samples > 16384)
        throw std::invalid_argument("ReadingSamples must be 256..16384");
    const unsigned n = samples.get<unsigned>();
    const double w = 2 * fw_pi * hz / band.rate;
    const auto settle = wait_ticks(hw, req);
    if (progress.pass)
        return routed_step(hw, band, hz, route, req, observer, progress, gain, n, w, settle, second_response);
    bx71_io_t io{};
    bx71_hw_io_get(hw,&io);
    PairRecord rec(n);
    progress.report("capture",band,n,hz);
    rec.acquire(hw,{n,band.divisor,route|BX71_SEQ_TONE,settle,hz,gain,nullptr});
    const auto &s=rec.stats;
    progress.report("settling",band,n,hz);
    std::complex<double> ratio;
    if(!io.external) {
        // The eight-sample self-test line starts empty. Remove its first
        // eight reference terms, not eight samples of the response.
        double aa=s.i[0],ab=s.q[0],bb=n*gain*gain-aa;
        if(route & BX71_RF_DELAY8_HALF) {
            for(int i=0;i<8;i++) {
                const double a=rec.get(i,0),b=(rec.get(i+1,0)-a*std::cos(w))/std::sin(w);
                aa-=a*a;ab-=a*b;bb-=b*b;
            }
        }
        const double det=aa*bb-ab*ab;
        if(!(det>1e-25)) throw std::runtime_error("Singular lock-in reference");
        ratio={(bb*s.i[1]-ab*s.q[1])/det,(aa*s.q[1]-ab*s.i[1])/det};
    } else {
        // External reference may have arbitrary phase and DC offset.
        // Measure both phasors independently in one coherent record.
        double c=0,d=0,cc=0,cd=0,dd=0,xc=0,xd=0,yc=0,yd=0;
        for(unsigned k=0;k<n;k++) {
            double a=std::cos(k*w),b=-std::sin(k*w);
            c+=a;d+=b;cc+=a*a;cd+=a*b;dd+=b*b;
            xc+=rec.get(k,0)*a;xd+=rec.get(k,0)*b;
            yc+=rec.get(k,1)*a;yd+=rec.get(k,1)*b;
        }
        cc-=c*c/n;cd-=c*d/n;dd-=d*d/n;
        auto fit=[&](double a,double b,double sum){
            a-=c*sum/n;b-=d*sum/n;
            return std::complex<double>(dd*a-cd*b,cc*b-cd*a)/(cc*dd-cd*cd);
        };
        auto ref=fit(xc,xd,s.sum[0]);
        if(std::abs(ref)<1e-7) throw std::runtime_error("Missing ADC reference");
        ratio=fit(yc,yd,s.sum[1])/ref;
    }
    auto level=[&](unsigned ch){return magnitude_db(std::sqrt(2*s.power[ch]/n));};
    J point=rec.timing();
    point.update(J{{"FrequencyHz",hz},{"SampleRateHz",band.rate},{"GainDb",magnitude_db(std::abs(ratio))},
                {"PhaseDeg",worksheet_phase_deg(phase_degrees(ratio))},{"Coherence",nullptr},
                {"ReferenceLevelDbfs",level(0)},{"ResponseLevelDbfs",level(1)},
                {"ReferenceGainDb",level(0)-magnitude_db(gain)},{"ResponseGainDb",level(1)-magnitude_db(gain)},
                {"ReadingSamples",n},{"Readings",1},{"CaptureSamples",n},
                {"SettlingMs",settle/100000.},{"RecordSeconds",n/band.rate}});
    if (req.contains("PhaseEstimator")) worksheet_phase(point,rec,1);
    if (observer) observer(rec.raw, {{"Mode","stepped"},{"Point",point}});
    return point;
}

} // namespace bx71
