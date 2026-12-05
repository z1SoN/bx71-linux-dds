"""通过本地 TCP 比较两个 bx71_daemon 的 SIM 响应、耗时和进程峰值工作集。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import socket
from statistics import median
import subprocess
import sys
import time

from test_fabric import requests
from test_linux_stack import local_rpc

try:
    import psutil
except ImportError:
    psutil = None


def workloads():
    # 不改动默认工作负载时，两次运行的归一化回包应逐字段一致。
    for n in (4096, 32768):
        yield f"scope-{n}", "dds_capture", dict(
            Channel=2, Samples=n, BenchSpectrum=True, Overlay=True, TriggerData=True,
            Window="Hann", Channels=[dict(Averages=3), dict(Averages=1)]), 24
    matrix = dict(Dut="matrix", Routing=dict(Matrix=True))
    yield "stepped", "rf_measure", dict(
        **matrix, Mode="stepped", ReadingSamples=16384, Points=201,
        SettlingAlgorithm="flat", SettlingPoints=3), 3
    yield "transfer", "rf_measure", dict(**matrix, Mode="transfer", Points=81, WelchFrames=7), 10
    # 多频段可暴露跨频段缓存，单频段用于隔离共享参考 FFT 的收益。
    yield "wide-transfer", "rf_measure", dict(**matrix, Mode="transfer", Points=81,
                                               StartHz=10, StopHz=25_000_000, WelchFrames=7), 5
    yield "log", "rf_measure", dict(**matrix, Mode="log", Points=41), 3


def connect(child, port):
    deadline = time.monotonic() + 10
    # Windows 上抢在服务开始监听前建连，可能让系统重试数秒。启动时间不计入请求延迟。
    time.sleep(.1)
    while child.poll() is None:
        try:
            return socket.create_connection(("127.0.0.1", port), timeout=30)
        except OSError:
            if time.monotonic() >= deadline:
                raise
            time.sleep(.05)
    raise RuntimeError(f"SIM exited with {child.returncode}")


def measure(exe, op, body, repeats):
    # 每个工况启动独立进程，避免前一次的大帧污染峰值。计时包含传输和客户端解码。
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    env = os.environ.copy()
    mingw = Path("C:/msys64/mingw64/bin")
    if os.name == "nt" and mingw.is_dir():
        env["PATH"] += os.pathsep + str(mingw)
    child = subprocess.Popen([str(exe.resolve()), "--mode", "sim", "--tcp", str(port)], env=env)
    try:
        with connect(child, port) as sock:
            if not local_rpc(sock, "capabilities", {})["SimulatedHardware"] or child.poll() is not None:
                raise RuntimeError("Expected a private SIM daemon")
            local_rpc(sock, "io_set", next(requests())[2])
            local_rpc(sock, op, body)
            elapsed = []
            for _ in range(repeats):
                start = time.perf_counter_ns()
                frame = local_rpc(sock, op, body)
                elapsed.append((time.perf_counter_ns() - start) / 1e6)
            peak = None
            if psutil:
                peak = getattr(psutil.Process(child.pid).memory_info(), "peak_wset", None)
            if op == "dds_capture":
                for channel in (frame, frame["Peer"]):
                    if "SpectrumError" in channel or channel["SampleCount"] != body["Samples"]:
                        raise ValueError("Incomplete spectrum")
                    del channel["CaptureMs"]
            elif frame["Passes"] != 2 or len(frame["Traces"]) != 4:
                raise ValueError("Incomplete matrix")
            digest = hashlib.sha256(json.dumps(frame, sort_keys=True).encode()).hexdigest()
            return median(elapsed), peak, digest
    finally:
        child.terminate()
        child.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("before", type=Path)
    parser.add_argument("after", type=Path)
    parser.add_argument("--rounds", type=int, default=4)
    args = parser.parse_args()
    if args.rounds < 1:
        parser.error("--rounds must be positive")
    if not psutil or os.name != "nt":
        print("峰值工作集仅在 Windows 安装 psutil 后记录。", file=sys.stderr)
    for name, op, body, repeats in workloads():
        runs = {"before": [], "after": []}
        # 交替先后顺序，减少机器负载和温度随时间变化造成的偏差。
        for i in range(args.rounds):
            for label in (runs if i % 2 == 0 else reversed(runs)):
                runs[label].append(measure(getattr(args, label), op, body, repeats))
        hashes = {item[2] for group in runs.values() for item in group}
        if len(hashes) != 1:
            raise ValueError(f"{name} returned different results")
        for label, group in runs.items():
            times, peaks, _ = zip(*group)
            print(json.dumps(dict(case=name, version=label, median_ms=median(times),
                                  peak_working_set_bytes=median(peaks) if all(peaks) else None,
                                  sha256=group[0][2])), flush=True)


if __name__ == "__main__":
    main()
