"""重放 APx500 归档，逐行比较 CH1 的九张图，另查高速模式中无信号的 CH2。"""
import argparse
import base64
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys

import numpy as np


def decode(value):
    return np.frombuffer(base64.b64decode(value, validate=True), dtype="<f8")


def encode(value):
    return base64.b64encode(np.asarray(value, dtype="<f8").tobytes()).decode()


def compare(reference, x, y, limit):
    # 不能截短或插值。长度、端点、内部频格、缺测位置都属于测试结果。
    a, b = reference
    x, y = np.asarray(x, float), np.asarray(y, float)
    stats = dict(ap=len(a), bx=len(x), limit=limit, passed=False)
    if not len(a) or a.shape != x.shape or b.shape != y.shape:
        return stats
    matched = np.isfinite(x) & np.isfinite(a) & (np.abs(a-x) <= 1e-9)
    valid = np.isfinite(b) & np.isfinite(y)
    stats.update(matched=int(matched.sum()), finite=int(valid.sum()),
                 bad_mask=int((np.isfinite(b) != np.isfinite(y)).sum()))
    if valid.any():
        error = np.abs(b[valid]-y[valid])
        stats.update(maximum=float(error.max()), worst_x=float(a[valid][error.argmax()]),
                     passed=bool(matched.all() and not stats["bad_mask"] and error.max() <= limit))
    return stats


def replay(tag, args, hashes, differences):
    def read(metric, channel=1):
        path = args.archive / f"{tag}_{metric}_ch{channel}.csv"
        hashes[path.name] = hashlib.sha256(path.read_bytes()).hexdigest()
        return np.loadtxt(path, delimiter=",", skiprows=1).T

    x, drive = read("Reference_Waveform")
    y, acquired = read("Acquired_Waveform")
    prefix = int(np.flatnonzero(y == 0)[0])
    if prefix != 480 or x[prefix] != 0:
        raise ValueError(f"{tag} does not have the expected 10 ms prefix")
    stagger = len(y)-len(x)
    cfg = dict(ChirpType=1, DurationSeconds=.35, LevelDbfs=-20., StartFrequencyHz=20.,
               StopFrequencyHz=20000., OutputPoints=0, PhaseMode=2, PreExcitationMs=0.,
               ResponseTailMs=50., ExtractHarmonics=True, LogChirpDcPrefixSamples=prefix,
               CrosstalkMode=3 if stagger else 0, Channels=dict(EqMode=0))
    request = dict(Config=cfg, SampleRate=48000, Primary=dict(Recorded=encode(acquired),
                   Reference=encode(drive), InputGainDb=0., LeakageOffsetSamples=stagger))
    if tag == "apx_2ch_ac10_hs":
        # 这次 CH2 全程为零。保留无信号分支的真实行为，不能计入正常曲线通过数。
        times, silent = read("Acquired_Waveform", 2)
        if not np.array_equal(times, y) or np.any(silent) or stagger <= 0:
            raise ValueError("Expected a silent, staggered second input in this recording")
        request["Secondary"] = dict(Recorded=encode(silent), Reference=encode(np.pad(drive, (stagger,0))),
                                    LeakageOffsetSamples=-stagger, Right=True, InputGainDb=0.)
    src, dest = args.output / (tag+".request"), args.output / (tag+".json")
    src.write_bytes(("measure\n"+json.dumps(request)).encode("ascii"))
    env = os.environ.copy()
    if os.name == "nt":
        env["PATH"] += os.pathsep+"C:/msys64/mingw64/bin"
    subprocess.run([args.daemon, "--mode", "sim", "--once", src, dest], env=env, check=True)
    return compare_reply(json.loads(dest.read_bytes()), tag, read, differences, len(y))


def compare_reply(reply, tag, read, differences, input_count):
    """供本机和 Cortex-A9 回放复用完全相同的逐频格判据。"""
    if tag == "apx_2ch_ac10_hs":
        _, gain = read("Gain", 2)
        _, phase = read("phase_Absolute_Phase", 2)
        if not np.isneginf(gain).all() or not np.isfinite(phase).all():
            raise ValueError("Unexpected AP silent channel results")
        if reply["Secondary"] is not None or not reply["SecondaryWarning"]:
            raise ValueError("A silent input was accepted or discarded without warning")
        differences[tag+"_ch2"] = dict(input_samples=input_count, ap_negative_infinite_gain=len(gain),
                                       ap_finite_phase=len(phase), bx_warning=reply["SecondaryWarning"])
    result = reply["Primary"]
    spectrum = result["MeasuredSpectrum"]
    hz = decode(spectrum["Frequencies"])
    metrics = {}
    for name, field in [("Gain", "GainDb"), ("RMS_Level", "LevelDbfs"),
                        ("Relative_Level_(1.00000_kHz)", "RelativeDb"),
                        ("phase_Absolute_Phase", "PhaseDeg")]:
        metrics[name] = compare(read(name), hz, decode(spectrum[field]), 1e-4 if field == "PhaseDeg" else 1e-5)
    delay = result["GroupDelay"]
    metrics["Group_Delay"] = compare(read("Group_Delay"), decode(delay["X"]), decode(delay["Y"])/1000, 1e-9)
    metrics["Impulse_Response"] = compare(read("Impulse_Response"), decode(result["ImpulseTimeMs"])/1000,
                                          decode(result["ImpulseResponse"]), 2e-7)
    harmonic = result["ProductLevels"]["2"]
    name = "Distortion_Product_Level_(H2)"
    metrics[name] = compare(read(name), decode(harmonic["X"]), decode(harmonic["Y"]), 1e-5)
    rows = result["ThdVsFreqPoints"]
    for name, field in [("THD_Ratio", "Ch1ThdNPercent"), ("THD_Level", "Ch1LevelDbfs")]:
        metrics[name] = compare(read(name), [p["FrequencyHz"] for p in rows], [p[field] for p in rows], 1e-5)
    return metrics


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("archive", "daemon", "output"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    args.output.mkdir(exist_ok=False, parents=True)
    hashes = {args.daemon.name: hashlib.sha256(args.daemon.read_bytes()).hexdigest()}
    results, differences = {}, {}
    for tag in ("apx_1ch_dc", "apx_1ch_ac10", "apx_2ch_ac10_hs"):
        results[tag] = replay(tag, args, hashes, differences)
    failed = [f"{tag}/{key}" for tag, metrics in results.items() for key, v in metrics.items() if not v["passed"]]
    report = dict(sha256=hashes, failed=failed, results=results, silent_channel_differences=differences)
    (args.output / "report.json").write_text(json.dumps(report, indent=2), encoding="utf8")
    print(sum(map(len, results.values())), "CH1 curves,", len(failed), "failed", failed, "CH2", differences)
    return int(bool(failed))


if __name__ == "__main__":
    sys.exit(main())
