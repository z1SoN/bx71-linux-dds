using System;
using System.IO;
using System.Linq;
using System.Collections.Generic;
using System.Text.Json;
using System.Text.Json.Serialization;
using ApxRemix.Core.Dsp;
using ApxRemix.Core.Models;

// Compile against the unmodified desktop Core DLL. Emit both the exact input
// frame and the full audio-band result, so the native port can select its bins.
static class TransferReference
{
    static int Main(string[] args)
    {
        string folder = args[0];
        Directory.CreateDirectory(folder);
        const int n = 16384;
        int fs = args.Length == 2 ? int.Parse(args[1]) : 48000;
        var x = new double[n];
        var y = new double[n];
        uint state = 73;
        int Noise() { state = unchecked(state * 1664525u + 1013904223u); return (int)(state >> 17) - 16384; }
        string pcm = Path.Combine(folder,"xy.bin");
        if (args.Length == 2)
        {
            using var stream = new BinaryReader(File.OpenRead(pcm));
            if (stream.BaseStream.Length != n*4) throw new InvalidDataException("Expected 16384 captured X/Y pairs");
            for (int i=0; i<n; ++i)
            {
                x[i] = stream.ReadInt16()/32768.0;
                y[i] = stream.ReadInt16()/32768.0;
            }
        }
        else using (var stream = new BinaryWriter(File.Create(pcm)))
        {
            for (int i=0; i<n; ++i)
            {
                short a = (short)(4000 + Noise()/2);
                x[i] = a / 32768.0;
                short b = (short)(-2300 + Noise()/7 + (i>=8 ? x[i-8]*16384 : 0)
                                    + (i>=11 ? x[i-11]*4096 : 0));
                y[i] = b / 32768.0;
                stream.Write(a); stream.Write(b);
            }
        }
        var all = new Dictionary<string,object>();
        foreach (var estimator in new[]{"H1","H2","MagnitudeOnly"})
        {
            var cfg = new TransferFunctionConfig { FftSize=4096, Averages=7, OutputPoints=0,
                CalculationMode=Enum.Parse<TransferFunctionCalculationMode>(estimator) };
            var r = TransferFunctionAnalyzer.Analyze(x,y,fs,cfg,true);
            all[estimator] = new { Delay = r.HasValidDelay ? (double?)r.EstimatedDelaySamples : null,
                r.MeanCoherence, r.ValidBandCount,
                Bins=r.FrfPoints.Select(p=>new { Hz=p.FrequencyHz, Gain=p.Ch1GainDb, Phase=p.MeasuredPhaseDeg,
                    p.Coherence, RefPsd=r.Spectra.ReferencePsd[(int)Math.Round(p.FrequencyHz*4096/fs)],
                    MeasPsd=r.Spectra.InputPsd[(int)Math.Round(p.FrequencyHz*4096/fs)] }) };
        }
        File.WriteAllText(Path.Combine(folder,"reference.json"),JsonSerializer.Serialize(all,
            new JsonSerializerOptions { NumberHandling=JsonNumberHandling.AllowNamedFloatingPointLiterals }));
        return 0;
    }
}
