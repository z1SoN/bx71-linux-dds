// 只在测试机运行。动态加载本机 APx500，不向产品链接、复制或发布原版程序集。
using System;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Runtime.CompilerServices;
using System.Linq;
using System.Collections.Generic;
using AudioPrecision.Processing.Signals;
using AudioPrecision.Processing.Measurements.Chirp;

class Original {
    static Assembly om, api;
    static Type descriptor;
    static string root;
    static object WindowType(string kind) {
        return Enum.Parse(api.GetType("AudioPrecision.API.WindowType", true), kind);
    }
    static void Write(string name, double[] values) {
        using (var f = new BinaryWriter(File.Create(Path.Combine(root, name + ".f64"))))
            foreach (double x in values) f.Write(x);
    }
    static object monitor;
    static void AnalyzeSpectrum(string name, int n, string kind, double rate=48000.0, int averages=1, bool reset=true) {
        var data = File.ReadAllBytes(Path.Combine(root, name + ".input"));
        if (data.Length != n * 8) throw new InvalidDataException(name);
        var pcm = new double[n];
        Buffer.BlockCopy(data, 0, pcm, 0, data.Length);
        object type = WindowType(kind);
        Write(name + ".window", (double[])descriptor.GetMethod("GenerateWindow").Invoke(
            null, new object[]{n, type, -Math.PI, Math.PI}));
        // 数字输入，DC 耦合、自由运行、一次采集。原版返回线性谱，不经过屏幕读数。
        var ws = om.GetType("AudioPrecision.Processing.Measurements.FreqDomainMeters.ProcessingWorksheetForSignalAnalyzer", true);
        var set = ws.GetMethod("SetNewAcquisition");
        var p = set.GetParameters();
        using (var w = (IDisposable)Activator.CreateInstance(descriptor, n, type, true, true)) {
            if (reset || monitor == null) monitor=Activator.CreateInstance(ws, 1);
            object r = set.Invoke(monitor, new object[]{
                new[]{pcm}, 0.0, w, Enum.Parse(p[3].ParameterType,"IsDigital"), new[]{true},
                n, 63, averages, rate, Enum.Parse(p[9].ParameterType,"FreeRun"), 0,
                Enum.Parse(p[11].ParameterType,"Power"), 0.0, 0.0});
            Write(name + ".spectrum", ((double[][])r.GetType().GetField("Spectrum").GetValue(r))[0]);
            Write(name + ".axis", (double[])r.GetType().GetField("FreqAxis").GetValue(r));
        }
    }
    static void Transfer(string name, int frames, bool q31) {
        const int n = 4096, hop = n / 2;
        byte[] pcm = File.ReadAllBytes(Path.Combine(root, name + ".input"));
        int stride=q31?8:4;
        if (pcm.Length != (n + (frames-1)*hop)*stride) throw new InvalidDataException(name);
        var t = om.GetType("AudioPrecision.Processing.Measurements.TransferFunction.TransferFunctionEstimate", true);
        using (var w = (IDisposable)Activator.CreateInstance(descriptor, n, WindowType("Hann"), true, true)) {
            object estimate = Activator.CreateInstance(t, 1, w);
            object result = null;
            for (int j = 0; j < frames; j++) {
                var x = new double[n];
                var y = new double[n];
                for (int k = 0; k < n; k++) {
                    int b = (j*hop + k)*stride;
                    x[k] = q31?BitConverter.ToInt32(pcm,b)/2147483648.0:BitConverter.ToInt16(pcm,b)/32768.0;
                    y[k] = q31?BitConverter.ToInt32(pcm,b+4)/2147483648.0:BitConverter.ToInt16(pcm,b+2)/32768.0;
                }
                result = t.GetMethod("AddAcquisition").Invoke(estimate,
                    new object[]{frames, 0.0, x, new[]{y}, 48000.0, true, true, 0.0, 0.0});
            }
            foreach (string key in new[]{"H1","H2","FrfMag","Coherence"})
                Write(name+"."+key, ((double[][])result.GetType().GetProperty(key).GetValue(result,null))[0]);
        }
    }
    // 在同一帧上同时读取两路，直接取原版以左声道为参考的角度与有效性。
    static void Phase(string name, bool q31) {
        var data = File.ReadAllBytes(Path.Combine(root,name+".input"));
        int stride=q31 ? 8 : 4;
        if (data.Length==0 || data.Length%stride!=0) throw new InvalidDataException(name);
        int n=data.Length/stride;
        var x = new double[n]; var y = new double[n];
        for (int i=0; i<n; i++) {
            x[i]=q31 ? BitConverter.ToInt32(data,8*i)/2147483648.0 : BitConverter.ToInt16(data,4*i)/32768.0;
            y[i]=q31 ? BitConverter.ToInt32(data,8*i+4)/2147483648.0 : BitConverter.ToInt16(data,4*i+2)/32768.0;
        }
        using (var w=(IDisposable)Activator.CreateInstance(descriptor,n,WindowType("BlackmanHarris"),true,true)) {
            var type=om.GetType("AudioPrecision.Processing.Measurements.FreqDomainMeters.ProcessingWorksheet",true);
            var ws=Activator.CreateInstance(type);
            var set=type.GetMethod("SetNewAcquisition");
            set.Invoke(ws,new object[]{new[]{x,y},new[]{true,true},null,w,
                Enum.Parse(set.GetParameters()[4].ParameterType,"IsDigital"),1.0,null,null,null,null,null,false});
            var angle=(double[])type.GetMethod("PhaseDiff",new[]{typeof(int)}).Invoke(ws,new object[]{0});
            Write(name+".phase",angle);
            Write(name+".bins",(double[])type.GetProperty("PeakFreqInBins").GetValue(ws,null));
        }
    }
    static void Filter(string name, string kind, double cutoff) {
        var t = om.GetType("AudioPrecision.Processing.TimeDomain.IIR.FilterDesigns", true);
        object f = t.GetMethod("CreateButter"+kind+"Filter").Invoke(null,
            new object[]{1, kind=="Highpass" ? 4 : 8, cutoff, 48000.0});
        var hz = new double[]{10,20,30,100,200,400,800,1000,5000,10000,15000,18000,20000,22000};
        Write(name+".hz", hz);
        Write(name+".gain", (double[])f.GetType().GetMethod("FrequencyResponse").Invoke(f,
            new object[]{hz,1.0/48000}));
    }
    // 全分析和单独的激励发生器是两个不同的测试。保留交给 FullAnalysis 的实际录音。
    static void Sweep(string name, double low, double high, int early, double gain, int direct) {
        const int fs=48000;
        var type=om.GetType("AudioPrecision.Processing.Measurements.Chirp.ChirpParams",true);
        var ctor=type.GetConstructors().Single(c=>c.GetParameters().Length==13);
        var none=Enum.Parse(ctor.GetParameters()[6].ParameterType,"None");
        object paramsObj=ctor.Invoke(new object[]{low, high, 0d, .35, .25+16d/fs, 0d, none, 1,
                                                 (double)fs, (double)fs, null, null, true});
        var signal=type.GetMethod("Signal",new[]{typeof(double),typeof(double)});
        var x=(double[])signal.Invoke(paramsObj,new object[]{(double)fs,0d});
        for(int i=0;i<x.Length;i++) x[i]*=.1;
        var y=new double[(int)type.GetProperty("AcqLen").GetValue(paramsObj,null)];
        for(int i=0;i<y.Length;i++) {
            int a=i-early, b=i-direct;
            if(a>=0 && a<x.Length) y[i]+=gain*(float)x[a];
            if(b>=0 && b<x.Length) y[i]+=(float)x[b];
            y[i]=(float)y[i];
        }
        Write(name+".reference",x);
        Write(name+".record",y);
        var full=type.GetMethod("FullAnalysis");
        var window=Activator.CreateInstance(full.GetParameters()[4].ParameterType);
        object r=full.Invoke(paramsObj,new object[]{y,0,0d,y.Length>>3,window,false});
        var t=r.GetType();
        Write(name+".delay",new[]{(double)(int)t.GetProperty("DelaySamples").GetValue(r,null),
                                  fs*(double)t.GetProperty("DelaySec").GetValue(r,null)});
        // 参考为 0.1 FS，发布为输出/输入之比。
        Write(name+".ir",((IEnumerable<double>)t.GetProperty("LinImpResp").GetValue(r,null)).Select(v=>v/.1).ToArray());
        Write(name+".time",((IEnumerable<double>)t.GetProperty("LinTimeAxis").GetValue(r,null)).ToArray());
        var resp=t.GetMethod("ReprocessImpulse").Invoke(r,new[]{window});
        foreach(string field in new[]{"LinFreqAxis","Level"})
            Write(name+"."+field,((IEnumerable<double>)resp.GetType().GetProperty(field).GetValue(resp,null)).ToArray());
    }
    // 用二进制参数保留半采样边界。只有解析器装好后才能解析厂商类型。
    [MethodImpl(MethodImplOptions.NoInlining)]
    static void Chirp(string name) {
        using (var f = new BinaryReader(File.OpenRead(Path.Combine(root,name+".input")))) {
            double fs=f.ReadDouble(), t0=f.ReadDouble(), t3=f.ReadDouble(), f1=f.ReadDouble();
            double f2=f.ReadDouble(), f3=f.ReadDouble();
            var chirp=SignalFactory.CreateChirp(t0,t3,f1,f2,f3);
            double[] times;
            Write(name+".signal", chirp.Signal(fs,out times));
            Write(name+".times", times);
        }
    }
    static int Main(string[] args) {
        string install = Path.GetFullPath(args[0]);
        root = Path.GetFullPath(args[1]);
        CultureInfo.CurrentCulture = CultureInfo.InvariantCulture;
        Environment.SetEnvironmentVariable("PATH", install + ";" + Path.Combine(install,"x86") + ";" + Environment.GetEnvironmentVariable("PATH"));
        AppDomain.CurrentDomain.AssemblyResolve += (s,e) => {
            string file = Path.Combine(install,new AssemblyName(e.Name).Name+".dll");
            return File.Exists(file) ? Assembly.LoadFrom(file) : null;
        };
        om = Assembly.LoadFrom(Path.Combine(install,"AudioPrecision.Om.dll"));
        api = Assembly.LoadFrom(Path.Combine(install,"AudioPrecision.API.dll"));
        Console.WriteLine(om.FullName + " " + om.Location);
        descriptor=om.GetType("AudioPrecision.Processing.Transforms.Fft.WindowDescriptor",true);
        int failures=0;
        foreach (string line in File.ReadLines(Path.Combine(root,"cases.txt")).Concat(
                                  File.ReadLines(Path.Combine(root,"steps.txt")))) {
            string[] c=line.Split(' ');
            try {
                switch (c[0]) {
                    case "monitor": AnalyzeSpectrum(c[1], int.Parse(c[2]), c[4], double.Parse(c[3]),int.Parse(c[5]),c[6]=="1"); break;
                    case "fft": AnalyzeSpectrum(c[1], int.Parse(c[2]), c[3]); break;
                    case "tf": Transfer(c[1], int.Parse(c[2]), false); break;
                    case "tf32": Transfer(c[1], int.Parse(c[2]), true); break;
                    case "phase": Phase(c[1],false); break;
                    case "phase32": Phase(c[1],true); break;
                    case "sweep": Sweep(c[1],double.Parse(c[2]),double.Parse(c[3]),int.Parse(c[4]),
                                        double.Parse(c[5]),int.Parse(c[6])); break;
                    case "filter": Filter(c[1], c[2], double.Parse(c[3])); break;
                    case "chirp": Chirp(c[1]); break;
                    default: throw new InvalidDataException(line);
                }
            } catch (Exception e) {
                Console.Error.WriteLine(c[1]+" "+e.GetBaseException().Message);
                failures++;
            }
        }
        return failures == 0 ? 0 : 1;
    }
}
