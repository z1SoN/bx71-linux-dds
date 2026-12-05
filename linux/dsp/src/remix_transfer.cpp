#include "fabric.hpp"
#include "response_math.hpp"
#include "levels.hpp"
#include "measure_math.hpp"
#include "remix_transfer.hpp"
#include "rf_bands.hpp"
#include <numeric>
#include <type_traits>

namespace bx71 {
namespace {
using C = std::complex<double>;
constexpr int nfft = 4096, hop = nfft / 2, half = nfft / 2 + 1;
enum class Estimate { H1, H2, Magnitude };
Estimate mode(const std::string &name) {
    if (name=="H1") return Estimate::H1;
    if (name=="H2") return Estimate::H2;
    if (name=="MagnitudeOnly") return Estimate::Magnitude;
    throw std::invalid_argument("Unknown FRF estimator");
}
// 一个频段、一份参考自谱。每个响应只保存自己的自谱和与这一参考的互谱。
struct ResponseSpectrum {
    Wave yy = Wave(half);
    std::vector<C> yx = std::vector<C>(half);
};
struct Spectra {
    Wave xx = Wave(half);
    std::vector<ResponseSpectrum> responses;
    int frames = 0;
    double window_power = 0;
    explicit Spectra(size_t count) : responses(count) {}
};
void transform(bx71_hw_t *hw, std::vector<float> &data, bool inverse = false)
{
    checkpoint();
    if (bx71_hw_fft_f32(hw, data.data(), data.data(), nfft, inverse))
        throw std::runtime_error(bx71_hw_last_error(hw));
}
// 两种口径用相同的分帧和互谱累加。仪表去均值，只有显式 Preview 才用单精度。
// 原始估计用于同 PCM 核对，按 AP 数字输入保留 DC，走软件双精度 FFT。
template<class Real>
Spectra accumulate(bx71_hw_t *hw, const BandSignals &input, bool raw=false)
{
    constexpr bool precise = std::is_same_v<Real,double>;
    const auto &x = input.reference;
    Spectra s(input.secondary.empty() ? 1 : 2);
    Wave window(nfft);
    for (int i = 0; i < nfft; ++i) {
        window[i] = 0.5 - 0.5 * std::cos(2 * fw_pi * i / nfft);
        s.window_power += window[i] * window[i] / nfft;
    }
    using Bins = std::vector<std::complex<Real>>;
    Bins X(nfft), Y(nfft);
    for (size_t off = 0; off + nfft <= x.size(); off += hop) {
        auto frame = [&](const Wave &samples, Bins &output) {
            auto begin = samples.begin() + off;
            const double mean = raw ? 0.0 : std::accumulate(begin, begin+nfft, 0.0)/nfft;
            // 原地变换后虚部留有上帧的频谱。每次装载实信号时必须一并清掉。
            for (int i = 0; i < nfft; ++i) {
                output[i] = {Real((samples[off+i]-mean)*window[i]), Real(0)};
            }
            checkpoint();
            if constexpr (precise) {
                sweep_dsp::transform(output);
            } else {
                // std::complex<float> 的数组按实部、虚部连续排列，供预览的 CPU FFT 原地处理。
                auto *iq = reinterpret_cast<float *>(output.data());
                if (bx71_hw_fft_f32(hw,iq,iq,nfft,0))
                    throw std::runtime_error(bx71_hw_last_error(hw));
            }
        };
        frame(x, X);
        for (int k = 0; k < half; ++k)
            s.xx[k] += std::norm(C(X[k]));
        // 每帧一次参考变换，随后复用 Y 暂存区。两响应的累加顺序各自保持不变。
        for (size_t lane=0; lane<s.responses.size(); ++lane) {
            auto &response = s.responses[lane];
            frame(lane ? input.secondary : input.primary, Y);
            for (int k = 0; k < half; ++k) {
                C a(X[k]), b(Y[k]);
                response.yy[k] += std::norm(b);
                response.yx[k] += b * std::conj(a);
            }
        }
        ++s.frames;
    }
    return s;
}
double ac_dbfs(const Wave &x)
{
    return 10 * std::log10(std::max(1e-32, 2 * sweep_dsp::levels(x).ac_power));
}
C transfer_at(const Wave &xx, const ResponseSpectrum &s, int k, double eps, Estimate estimator)
{
    if (estimator == Estimate::H1) return s.yx[k] / (xx[k] + eps);
    if (estimator == Estimate::Magnitude) return {std::sqrt(s.yy[k] / std::max(1e-24, xx[k])), 0};
    if (std::abs(s.yx[k]) <= 1e-24) return {NAN, NAN};
    return s.yy[k] / std::conj(s.yx[k]);
}
} // namespace

struct BinSelection {
    int first, last;
    std::vector<int> display;
};
static BinSelection select_bins(double rate, double start, double stop, const Wave &targets)
{
    if (!(start > 0 && stop > start && stop <= rate / 2) || targets.empty())
        throw std::invalid_argument("Invalid FRF band or point count");
    const double df = rate / nfft;
    const int first = std::max(1, int(std::ceil(start / df - 1e-12)));
    const int last = std::min(half - 2, int(std::floor(stop / df + 1e-12)));
    if (first > last) throw std::invalid_argument("Requested FRF band contains no FFT bins");
    BinSelection bins{first, last, {}};
    for (double f : targets) {
        int k = std::clamp(int(std::nearbyint(f / df)), first, last);
        if (bins.display.empty() || k != bins.display.back()) bins.display.push_back(k);
    }
    return bins;
}
static J analyze_response(const Spectra &s, size_t lane, double rate, const BinSelection &bins,
                          Estimate m, double ref_level, const Wave &y, bx71_hw_t *hw, bool precise)
{
    const size_t count = y.size();
    const auto &response = s.responses.at(lane);
    const double out_level = ac_dbfs(y);
    const bool ref_ok = ref_level >= -90, out_ok = out_level >= -90;
    const double peak = *std::max_element(s.xx.begin() + 1, s.xx.end() - 1);
    const double norm = 4.0 / (double(nfft) * nfft * s.window_power * s.frames);
    const double threshold = std::max(peak * std::pow(10., -4.5), 1e-9 / norm);
    const double eps = std::max(peak * 1e-10, 1e-24), df = rate / nfft;
    const int first = bins.first, last = bins.last;
    // 所有频格参与相位展开和相干度平均。display 已按频率递增去重，
    // 仅给真正要返回的频格分配 JSON，稀疏显示仍保留格间的整圈相位。
    J points = J::array();
    size_t next = 0;
    double sum_coh = 0, prev = NAN;
    int valid = 0;
    for (int k = first; k <= last; ++k) {
        const bool excited = ref_ok && s.xx[k] >= threshold;
        double phase = NAN, coherence = NAN;
        C h{};
        if (!excited) {
            prev = NAN;
        } else {
            ++valid;
            if (out_ok) {
                h = transfer_at(s.xx, response, k, eps, m);
                if (m != Estimate::Magnitude) phase = phase_degrees(h);
                if (std::isfinite(phase)) {
                    if (phase <= -180) phase = 180;
                    prev = unwrap_degrees(prev, phase);
                }
                const double denom = s.xx[k] * response.yy[k];
                const double coh = denom > 1e-24 ? std::clamp(std::norm(response.yx[k]) / denom, 0., 1.) : 0.;
                sum_coh += coh;
                if (s.frames >= 2) coherence = coh;
            } else {
                coherence = 0;
            }
        }
        if (next == bins.display.size() || bins.display[next] != k) continue;
        ++next;
        J point{{"FrequencyHz", k * df},
                {"SampleRateHz", rate},
                {"ReferencePsd", 4 * s.xx[k] / (s.frames * rate * nfft * s.window_power)},
                {"OutputPsd", 4 * response.yy[k] / (s.frames * rate * nfft * s.window_power)},
                {"IsValid", excited && out_ok && std::isfinite(std::abs(h))},
                {"GainDb", excited && out_ok ? J(magnitude_db(std::abs(h))) : J(nullptr)},
                {"PhaseDeg", std::isfinite(phase) ? J(phase) : J(nullptr)},
                {"UnwrappedPhaseDeg", std::isfinite(phase) ? J(prev) : J(nullptr)},
                {"Coherence", std::isfinite(coherence) ? J(coherence) : J(nullptr)}};
        points.push_back(std::move(point));
    }
    double mean_coh = valid && s.frames >= 2 ? sum_coh / valid : NAN;
    J result = {{"SampleRateHz", rate},
                {"FftSize", nfft},
                {"Frames", s.frames},
                {"CaptureSamples", count},
                {"BinHz", df},
                {"HopSamples", hop},
                {"DelaySamples", nullptr},
                {"MeanCoherence", mean_coh},
                {"ReferenceRmsDbfs", ref_level},
                {"OutputRmsDbfs", out_level},
                {"ReferencePowerThreshold", threshold},
                {"PowerNormalization", norm},
                {"HasValidReference", ref_ok && valid > 0},
                {"HasValidOutput", out_ok},
                {"ValidBandCount", valid},
                {"TotalBandCount", last - first + 1}};
    result["Points"] = std::move(points);
    if (!ref_ok || !out_ok || m == Estimate::Magnitude || double(valid) / (last - first + 1) < .15)
        return result;
    // Reconstruct IR from ALL excited bins, including bins outside the plot.
    std::vector<C> exact(precise ? nfft : 0);
    std::vector<float> ir(precise ? 0 : nfft * 2);
    for (int k = 0; k < half; ++k) {
        C h = s.xx[k] >= threshold ? transfer_at(s.xx, response, k, eps, m) : C{};
        if (!std::isfinite(h.real()) || !std::isfinite(h.imag())) continue;
        if (precise) {
            exact[k]=h;
            if (k>0 && k<half-1) exact[nfft-k]=std::conj(h);
            continue;
        }
        ir[2 * k] = float(h.real());
        ir[2 * k + 1] = float(h.imag());
        if (k > 0 && k < half - 1) {
            ir[2 * (nfft - k)] = ir[2 * k];
            ir[2 * (nfft - k) + 1] = -ir[2 * k + 1];
        }
    }
    if (precise) sweep_dsp::transform(exact,true);
    else transform(hw, ir, true);
    auto sample_at=[&](int k)->double {return precise ? exact[k].real() : ir[2*k];};
    int best = 0;
    double energy = 0;
    for (int k = 0; k < nfft; ++k) {
        if (std::abs(sample_at(k)) > std::abs(sample_at(best))) best = k;
        energy += sample_at(k)*sample_at(k);
    }
    double amplitude = std::abs(sample_at(best)),
           crest = energy > 1e-36 ? amplitude / std::sqrt(energy / nfft) : 0;
    int lag=best<=nfft/2?best:best-nfft;
    result["ImpulseCrest"]=crest;
    if (s.frames>=2 && mean_coh>=.25 && amplitude*nfft>1e-6 && crest>=5) result["DelaySamples"]=lag;
    result["ImpulseStartSample"]=lag-16;
    for (int offset=-16; offset<48;++offset) result["ImpulseResponse"].push_back(sample_at((best+offset+nfft)%nfft));
    return result;
}

static Wave display_grid(double start,double stop,int count) {
    if (count<2 || count>201) throw std::invalid_argument("Points must be between 2 and 201");
    Wave targets(count);
    for (int i=0;i<count;++i) targets[i]=start*std::pow(stop/start,double(i)/(count-1));
    targets.front()=start;
    targets.back()=stop;
    return targets;
}

// 输出未施加显示门限的全部频格。两路 H 都是复数交错排列，幅值和相干度为线性量。
// 分母为零时保留 IEEE 非有限值，不能在序列化时用 0 替换未定义的读数。
static J estimator_bins(const Spectra &s, size_t lane)
{
    const auto &r = s.responses.at(lane);
    Wave h1(2*half), h2(2*half), magnitude(half), coherence(half);
    for (int k=0; k<half; ++k) {
        const C a = r.yx[k]/s.xx[k];
        const C b = r.yy[k]/std::conj(r.yx[k]);
        h1[2*k]=a.real(); h1[2*k+1]=a.imag();
        h2[2*k]=b.real(); h2[2*k+1]=b.imag();
        magnitude[k]=std::sqrt(r.yy[k]/s.xx[k]);
        coherence[k]=std::norm(r.yx[k])/(s.xx[k]*r.yy[k]);
    }
    return {{"H1",packed(h1)},{"H2",packed(h2)},{"FrfMag",packed(magnitude)},
            {"Coherence",packed(coherence)},{"BinCount",half},{"Frames",s.frames}};
}

static J analyze_band(bx71_hw_t *hw, const BandSignals &signals, double rate, const BinSelection &bins,
                      Estimate estimator, J *peer, bool include_raw, bool precise=true)
{
    const size_t count = signals.reference.size();
    if (count < nfft || count > BX71_RF_MAX_SAMPLES || (count-nfft)%hop)
        throw std::invalid_argument("Invalid FRF record");
    const double ref_level = ac_dbfs(signals.reference);
    J main;
    {
        const auto spectra = precise ? accumulate<double>(hw,signals) : accumulate<float>(hw,signals);
        main = analyze_response(spectra,0,rate,bins,estimator,ref_level,signals.primary,hw,precise);
        if (peer) *peer = analyze_response(spectra,1,rate,bins,estimator,ref_level,signals.secondary,hw,precise);
    }
    if (include_raw) {
        const auto raw = accumulate<double>(hw,signals,true);
        main["RawEstimator"] = estimator_bins(raw,0);
        if (peer) (*peer)["RawEstimator"] = estimator_bins(raw,1);
    }
    return main;
}

J remix_transfer_q31(bx71_hw_t *hw, const std::vector<int32_t> &xy, double rate,
                    double start, double stop, int points, const std::string &estimator, bool include_raw)
{
    if (xy.size()%2 || xy.size()>2*BX71_RF_MAX_SAMPLES) throw std::invalid_argument("Invalid Q31 pairs");
    BandSignals signals(xy.size()/2);
    for (size_t i=0; i<xy.size()/2; ++i) {
        signals.reference[i]=from_q31(xy[2*i]);
        signals.primary[i]=from_q31(xy[2*i+1]);
    }
    return analyze_band(hw,signals,rate,select_bins(rate,start,stop,display_grid(start,stop,points)),
                        mode(estimator),nullptr,include_raw);
}

J remix_transfer(bx71_hw_t *hw,const J &req,double start,double stop,int points,uint32_t route,const RfProgress &progress,J *peer) {
    const std::string estimator=req.value("Estimator",std::string("H1"));
    const bool include_raw = req.value("IncludeRawEstimator",false);
    auto count=req.value("WelchFrames",J(7));
    if (!count.is_number_integer() || count<1 || count>7) throw std::invalid_argument("WelchFrames must be 1..7");
    const int length=nfft+(count.get<int>()-1)*hop;
    const bool precise=req.value("Precision",std::string("Precise"))=="Precise";
    const auto bands=rf_bands(start,stop);
    J result={{"Points",J::array()},{"Bands",J::array()},{"DelaySamples",nullptr},{"SampleRateHz",nullptr},
              {"Estimator",estimator},{"Frames",count},{"CaptureSamples",length*bands.size()}};
    const auto targets=display_grid(start,stop,points);
    size_t next=0,total=0;
    double previous_hz=-1;
    std::vector<std::pair<RfBand,BinSelection>> plan;
    // Split the requested log grid across bands. A boundary shared by two
    // captures belongs to the upper band; disclose each effective clock.
    for (size_t i=0;i<bands.size();++i) {
        const auto &b=bands[i];
        Wave local;
        while (next<targets.size() && (i+1==bands.size() || targets[next]<b.stop))
            local.push_back(targets[next++]);
        if (local.empty()) continue;
        auto bins=select_bins(b.rate,b.start,b.stop,local);
        for (int k:bins.display) {
            const double hz=k*(b.rate/nfft);
            if (hz!=previous_hz) ++total;
            previous_hz=hz;
        }
        plan.emplace_back(b, std::move(bins));
    }
    if (progress.total) progress.total(total);
    if (peer) *peer = result;
    const Estimate estimate = mode(estimator);
    for (const auto &[b, bins] : plan) {
        checkpoint();
        progress.report("capture", b, length);
        BandSignals input(length, peer != nullptr);
        J timing = J::object();
            PairRecord record(length);
            bx71_sequence_t seq{uint32_t(length), b.divisor, route | BX71_RF_PRBS, 0, 0, .5, nullptr};
            if (progress.pass) progress.pass->capture(record,hw,seq);
            else record.acquire(hw,seq);
            input.decode(record,progress.pass,nullptr);
            timing = record.timing();
        progress.report("analysis",b,length);
        J second;
        auto band = analyze_band(hw,input,b.rate,bins,estimate,peer ? &second : nullptr,include_raw,precise);
        auto publish = [&](J &dest, J &data, bool notify) {
            data.update(timing);
            if (bands.size()==1) {
                // 大数组只随频段返回一次，不复制到全局结果。
                J raw;
                if (include_raw) { raw = std::move(data["RawEstimator"]); data.erase("RawEstimator"); }
                dest=data;
                if (include_raw) data["RawEstimator"] = std::move(raw);
                dest["Estimator"]=estimator;
                dest["Bands"]=J::array();
                if (notify && progress.point) for (const auto &p : dest.at("Points")) progress.point(p);
            } else for (auto &p : data.at("Points")) {
                if (!dest["Points"].empty() && p["FrequencyHz"]==dest["Points"].back()["FrequencyHz"]) continue;
                dest["Points"].push_back(std::move(p));
                if (notify && progress.point) progress.point(dest["Points"].back());
            }
            data.erase("Points");
            data["StartHz"]=b.start;
            data["StopHz"]=b.stop;
            data["Divisor"]=b.divisor;
            dest["Bands"].push_back(std::move(data));
        };
        publish(result,band,true);
        if (peer) publish(*peer,second,false);
    }
    result["CaptureSamples"]=length*result.at("Bands").size();
    if (peer) (*peer)["CaptureSamples"]=result["CaptureSamples"];
    return result;
}
}
