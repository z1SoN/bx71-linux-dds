using System.Security.Cryptography;
using System.Text.Json;
using ApxRemix.Core.Models;
using ApxRemix.Core.Dsp;

// This executable uses the user's installed Remix DLL, never a recompiled
// imitation. Preserve the capture width and keep analytic tests separate.
if (args.Length != 1) throw new ArgumentException("Pass the paired fixture directory");
const int rate = 48000;
var worst = new SortedDictionary<string,double>();
var observations = new SortedDictionary<string,int>();
var sources = new SortedDictionary<string,int>();
var failures = new SortedDictionary<string,int>();
void compare(string key,double a,double b,double limit)
{
    double error=Math.Abs(a-b);
    worst[key]=Math.Max(worst.GetValueOrDefault(key),error);
    observations[key]=observations.GetValueOrDefault(key)+1;
    if (!(error <= limit)) failures[key] = failures.GetValueOrDefault(key)+1;
}
double[] unpack(JsonElement encoded)
{
    byte[] bytes=Convert.FromBase64String(encoded.GetString()!);
    double[] wave=new double[bytes.Length/8];
    Buffer.BlockCopy(bytes,0,wave,0,bytes.Length);
    return wave;
}
var files=Directory.GetFiles(args[0],"*.xy").OrderBy(f=>int.Parse(Path.GetFileNameWithoutExtension(f))).ToArray();
if (files.Length==0) throw new Exception("Missing captured records");
int log=0, stepped=0;
using var digest=IncrementalHash.CreateHash(HashAlgorithmName.SHA256);
foreach (var file in files) {
    using var doc=JsonDocument.Parse(File.ReadAllText(Path.ChangeExtension(file,".json")));
    var meta=doc.RootElement;
    string source=meta.GetProperty("FixtureSource").GetString()!;
    sources[source]=sources.GetValueOrDefault(source)+1;
    byte[] raw=File.ReadAllBytes(file);
    digest.AppendData(raw);
    // 实板与 SIM 统一使用交错 Q31，缺少格式标记的记录必须拒绝。
    if (meta.GetProperty("PcmBits").GetInt32()!=32 || raw.Length==0 || raw.Length%8!=0)
        throw new InvalidDataException(file);
    double[] x=new double[raw.Length/8], y=new double[x.Length];
    for (int i=0;i<x.Length;++i) {
        x[i]=BitConverter.ToInt32(raw,8*i)/2147483648.0;
        y[i]=BitConverter.ToInt32(raw,8*i+4)/2147483648.0;
    }
    if (meta.GetProperty("Mode").GetString()=="log") {
        ++log;
        var cfg=meta.GetProperty("Config").Deserialize<ContinuousSweepConfig>()!;
        var prepared=Bx71SweepWorkflow.Prepare(new(cfg,rate,rate,true,false)).Output.Left;
        var exported=unpack(meta.GetProperty("Prepared"));
        compare("log drive count",prepared.Length,exported.Length,0);
        for (int i=0;i<prepared.Length;++i) compare("log drive FS",prepared[i],exported[i],1e-10);
        var sweep=ContinuousSweepAnalyzer.AnalyzeDeconvolution(y,x,rate,cfg);
        compare("log delay samples",sweep.EstimatedDelaySamples,meta.GetProperty("DelaySamples").GetInt32(),0);
        compare("log fractional delay samples",sweep.EstimatedDelayMs*rate/1000,
                meta.GetProperty("FractionalDelaySamples").GetDouble(),.004);
        var impulse=unpack(meta.GetProperty("Impulse"));
        compare("log impulse count",sweep.ImpulseResponse.Length,impulse.Length,0);
        for (int i=0;i<impulse.Length;++i) compare("log impulse FS",sweep.ImpulseResponse[i],impulse[i],2e-7);
        var native=meta.GetProperty("ResponsePoints");
        compare("log response count",sweep.ResponsePoints.Count,native.GetArrayLength(),0);
        for (int i=0;i<sweep.ResponsePoints.Count;++i) {
            var p=sweep.ResponsePoints[i];
            compare("log normalized Hz",p.FrequencyHz,native[i].GetProperty("FrequencyHz").GetDouble(),1e-7);
            compare("log gain dB",p.Ch1GainDb,native[i].GetProperty("Ch1GainDb").GetDouble(),1e-5);
            compare("log relative dB",p.Ch1RelativeDb,native[i].GetProperty("Ch1RelativeDb").GetDouble(),1e-5);
            compare("log unwrapped degrees",p.MeasuredPhaseDeg!.Value,native[i].GetProperty("MeasuredPhaseDeg").GetDouble(),1e-4);
        }
        continue;
    }
    // 核对实际注入的延迟或双抽头模型。独立校验 Q31 原码与同步检波结果。
    ++stepped;
    var pt=meta.GetProperty("Point");
    double w=2*Math.PI*pt.GetProperty("FrequencyHz").GetDouble()/pt.GetProperty("SampleRateHz").GetDouble();
    bool delay=source=="SIM digital loopback delay8";
    bool fir=source.StartsWith("Independent FIR ");
    if (!delay && !fir && source!="SIM digital loopback direct") throw new InvalidDataException(source);
    compare("analytic Q31 pair count",x.Length,pt.GetProperty("ReadingSamples").GetInt32(),0);
    double cc=0,ss=0,cs=0,xc=0,xs=0,yc=0,ys=0;
    for(int i=0;i<x.Length;i++) {
        double expected=x[i];
        if (delay) expected=i<8 ? 0 : Math.Floor(x[i-8]*1073741824.0)/2147483648.0;
        if (fir) {
            long tap(int offset,int divisor) => i<offset ? 0 : BitConverter.ToInt32(raw,8*(i-offset))/divisor;
            expected=(1800L*65536+tap(3,2)+tap(5,4))/2147483648.0;
        }
        compare("analytic Q31 output FS",expected,y[i],0);
        double c=Math.Cos(i*w),s=Math.Sin(i*w);
        cc+=c*c;ss+=s*s;cs+=c*s;xc+=x[i]*c;xs+=x[i]*s;yc+=y[i]*c;ys+=y[i]*s;
    }
    System.Numerics.Complex fit(double a,double b) => new(ss*a-cs*b,cs*a-cc*b);
    var ratio=delay ? System.Numerics.Complex.FromPolarCoordinates(.5,-8*w) : fit(yc,ys)/fit(xc,xs);
    compare("analytic Q31 phase degrees",Math.IEEERemainder(pt.GetProperty("PhaseDeg").GetDouble()-ratio.Phase*180/Math.PI,360),0,1e-4);
    compare("analytic Q31 gain dB",pt.GetProperty("GainDb").GetDouble(),20*Math.Log10(ratio.Magnitude),1e-5);
}
Console.WriteLine(JsonSerializer.Serialize(new {
    Assembly=typeof(FrequencyResponseSweeper).Assembly.GetName().FullName,
    AssemblySha256=Convert.ToHexString(SHA256.HashData(File.ReadAllBytes(typeof(FrequencyResponseSweeper).Assembly.Location))),
    PairedPcmSha256=Convert.ToHexString(digest.GetHashAndReset()),LogRecords=log,SteppedRecords=stepped,
    AnalyticQ31Records=stepped,Sources=sources,MaximumAbsoluteError=worst,Observations=observations,Failures=failures
},new JsonSerializerOptions{WriteIndented=true}));
if(failures.Count!=0) Environment.ExitCode=1;
