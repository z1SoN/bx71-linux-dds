using ApxRemix.App.Controls;
using Avalonia;
using ApxRemix.Core.Models;
using ApxRemix.Core.Dsp;
using System.Security.Cryptography;
using System.Globalization;

CultureInfo.CurrentCulture=CultureInfo.InvariantCulture;
if(args is ["--loopback",var directory,var length,var rateText]) {
    int count=int.Parse(length);
    var generator=new SignalGeneratorDsp();
    double[] silence=new double[count];
    generator.FillBlock(new GeneratorConfig { IsEnabled=false },int.Parse(rateText),silence,new double[count]);
    if(silence.Any(x=>x!=0)) throw new InvalidDataException("Unexpected source");
    // 用本机 Remix 的实际输出混音器处理静音块，避免以自行合成的白噪声代替回环输出。
    var type=typeof(FftEngine).Assembly.GetType("ApxRemix.Core.Audio.ApxLoopbackOutputMixer",true)!;
    var encode=type.GetMethod("Encode",[typeof(ReadOnlySpan<double>),typeof(Span<byte>),typeof(bool)])!
        .CreateDelegate<EncodeBlock>(Activator.CreateInstance(type,true));
    foreach(bool dither in new[]{false,true}) {
        byte[] pcm=new byte[4*count];
        encode(silence,pcm,dither);
        File.WriteAllBytes(Path.Combine(directory,dither?"dither24.i32":"silent.i32"),pcm);
    }
    return;
}
var root=args.Single();
using var plots=new BinaryWriter(File.Create(Path.Combine(root,"remix.plots")));
var scale=new LiveDisplayRange();
int frame=0;
var assembly=typeof(FftEngine).Assembly;
Console.WriteLine($"{assembly.FullName} {Convert.ToHexString(SHA256.HashData(File.ReadAllBytes(assembly.Location)))}");
var average=new ApxRemix.App.ViewModels.MonitorPowerAverage();
foreach (var line in File.ReadLines(Path.Combine(root,"cases.txt"))) {
    var c=line.Split(' ');
    if (c[0]!="monitor") throw new InvalidDataException(line);
    int n=int.Parse(c[2]), rate=int.Parse(c[3]);
    var type=c[4]=="None" ? FftWindowType.Rectangular : Enum.Parse<FftWindowType>(c[4]);
    string prefix=Path.Combine(root,c[1]);
    var data=File.ReadAllBytes(prefix+".input");
    if (data.Length!=8*n) throw new InvalidDataException(prefix);
    double[] pcm=new double[n];
    Buffer.BlockCopy(data,0,pcm,0,data.Length);
    // 直接走 Bench 监视器入口。普通 FFT 的加权去直流会改变最低几个频格。
    if(c[6]=="1") average=new ApxRemix.App.ViewModels.MonitorPowerAverage();
    var result=AudioMetricsAnalyzer.AnalyzeMonitorSpectrum(pcm,pcm,rate,n,type);
    average.Apply([result.Ch1PeakPower],[result.Ch1MagnitudeDbfs],int.Parse(c[5]));
    if (result.FftSize!=n) throw new InvalidDataException("Changed FFT length");
    void Write(string suffix,double[] values) {
        using var file=new BinaryWriter(File.Create(prefix+".remix."+suffix));
        foreach (var value in values) file.Write(value);
    }
    Write("window",FftEngine.CreateWindow(n,type).Coefficients);
    Write("db",result.Ch1MagnitudeDbfs);
    Write("power",result.Ch1PeakPower);
    Write("axis",result.FrequenciesHz);
    var x=result.FrequenciesHz;
    // 与 LVGL 收到的 float 频格精度一致。故意保留低于显示下限的输入，检验板端裁切。
    var raw=result.Ch1PeakPower.Select(p=>(float)(10*Math.Log10(Math.Max(1e-60,p)))).ToArray();
    // APx 虚拟回环的实际图表保留 -180 以下的读数。复用 Remix 的取点与缩放，
    // 输入原始功率，另外保存其 UI 默认限制后的 db 供比较。
    var y=raw.Select(v=>v == -600 ? double.NaN : (double)v).ToArray();
    foreach (int width in new[]{313,475,714,800}) {
        double left=width==800?0:20, right=width==800?rate/2:100000;
        var observed=SpectrumRange.FindExtrema([(x,y)], left, right);
        var range=scale.Update(observed is {} limits?SpectrumRange.Fit(limits):(-195d,5d),observed);
        plots.Write(width);
        plots.Write(x.Length);
        plots.Write(++frame);
        foreach(var v in new[]{left,right,(double)rate/n,range.Min,range.Max}) plots.Write(v);
        foreach(var v in raw) plots.Write(v);
        var points=new List<Point>();
        var trace=new TracePoints.Envelope(points.Add);
        var (first,end)=TracePoints.Near(x,left,right);
        for(int j=first;observed!=null && j<end;j++) {
            if(left>0 && x[j]<=0) continue;
            double r=left>0?Math.Log(x[j]/left)/Math.Log(right/left):x[j]/right;
            trace.Add(new Point(width*r,raw[j]));
        }
        trace.Flush();
        plots.Write(points.Count);
        foreach(var pt in points) {
            plots.Write((int)Math.Round(100000*pt.X/width,MidpointRounding.AwayFromZero));
            plots.Write((int)Math.Round(100*pt.Y,MidpointRounding.AwayFromZero));
        }
    }
}

delegate void EncodeBlock(ReadOnlySpan<double> samples,Span<byte> destination,bool dither);
