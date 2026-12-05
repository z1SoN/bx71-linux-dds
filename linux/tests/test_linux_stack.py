"""检查双通道 C 接口、当前 RPC 和 CPU 测量服务。"""
import base64
import ctypes
import json
import math
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import time

REPO = Path(__file__).resolve().parents[2]
BUILD_DIR = Path(os.environ.get("BX71_HOST_BUILD", REPO / "build/linux-stack-host"))
IS_WIN = os.name == "nt"


class Bx71HwCaps(ctypes.Structure):
    _fields_ = [
        ("magic", ctypes.c_uint32),
        ("pl_version", ctypes.c_uint32),
        ("caps_flags", ctypes.c_uint32),
    ]


class Bx71DdsState(ctypes.Structure):
    _fields_ = [
        ("wave_type", ctypes.c_uint32),
        ("pinc", ctypes.c_uint32),
        ("sample_div", ctypes.c_uint32),
        ("sample_rate_hz", ctypes.c_uint32),
        ("gain_q15", ctypes.c_uint32),
        ("loopback_sel", ctypes.c_uint32),
        ("actual_freq_hz", ctypes.c_double),
    ]


class Bx71BiquadSection(ctypes.Structure):
    _fields_ = [
        ("b0", ctypes.c_double),
        ("b1", ctypes.c_double),
        ("b2", ctypes.c_double),
        ("a1", ctypes.c_double),
        ("a2", ctypes.c_double),
    ]


def test_libbx71_hw():
    lib_path = BUILD_DIR / ("bx71_hw.dll" if IS_WIN else "libbx71_hw.so")
    if IS_WIN and not lib_path.exists():
        lib_path = BUILD_DIR / "libbx71_hw.dll"  # CMake's MinGW prefix
    if IS_WIN:
        mingw_bin = Path("C:/msys64/mingw64/bin")
        if mingw_bin.is_dir():
            os.add_dll_directory(str(mingw_bin))
        os.add_dll_directory(str(BUILD_DIR))
    lib = ctypes.CDLL(str(lib_path))

    lib.bx71_hw_open.argtypes = [ctypes.c_int]
    lib.bx71_hw_open.restype = ctypes.c_void_p
    lib.bx71_hw_close.argtypes = [ctypes.c_void_p]
    lib.bx71_hw_get_caps.argtypes = [ctypes.c_void_p, ctypes.POINTER(Bx71HwCaps)]
    lib.bx71_hw_get_caps.restype = ctypes.c_int
    lib.bx71_hw_fft_f32.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_float),
        ctypes.POINTER(ctypes.c_float),
        ctypes.c_uint32,
        ctypes.c_int,
    ]
    lib.bx71_hw_fft_f32.restype = ctypes.c_int
    lib.bx71_hw_rta_spectrum_f32.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_float),
        ctypes.POINTER(ctypes.c_float),
        ctypes.c_uint32,
    ]
    lib.bx71_hw_rta_spectrum_f32.restype = ctypes.c_int
    lib.bx71_hw_dds_config.argtypes = [
        ctypes.c_void_p,
        ctypes.c_int,
        ctypes.c_double,
        ctypes.c_double,
        ctypes.c_uint32,
        ctypes.c_int,
        ctypes.POINTER(Bx71DdsState),
    ]
    lib.bx71_hw_dds_config.restype = ctypes.c_int
    lib.bx71_hw_io_capture.argtypes = [ctypes.c_void_p,ctypes.POINTER(ctypes.c_int32),
                                          ctypes.c_uint32,ctypes.c_void_p]
    lib.bx71_hw_dds_set_enabled.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.bx71_hw_dds_is_enabled.argtypes = [ctypes.c_void_p]
    lib.bx71_hw_biquad_load.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.POINTER(Bx71BiquadSection),
        ctypes.c_uint32,
        ctypes.c_double,
        ctypes.c_int,
    ]
    lib.bx71_hw_biquad_load.restype = ctypes.c_int
    lib.bx71_hw_biquad_reset.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32]
    lib.bx71_hw_biquad_reset.restype = ctypes.c_int
    lib.bx71_hw_biquad_process.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_double),
        ctypes.POINTER(ctypes.c_double),
        ctypes.c_uint32,
    ]
    lib.bx71_hw_biquad_process.restype = ctypes.c_int
    lib.bx71_hw_biquad_process_tdm.argtypes = [
        ctypes.c_void_p,
        ctypes.c_uint32,
        ctypes.c_uint32,
        ctypes.POINTER(ctypes.c_double),
        ctypes.POINTER(ctypes.c_double),
        ctypes.c_uint32,
    ]
    lib.bx71_hw_biquad_process_tdm.restype = ctypes.c_int

    hw = lib.bx71_hw_open(2)  # BX71_HW_MODE_SIM
    assert hw, "bx71_hw_open(SIM) failed"
    try:
        caps = Bx71HwCaps()
        assert lib.bx71_hw_get_caps(hw, ctypes.byref(caps)) == 0
        assert caps.magic == 0x42583732, hex(caps.magic)
        assert caps.pl_version == 0x00050200 and caps.caps_flags & 0x800
        # 已移除的导出符号必须在 ABI 层消失。
        for symbol in ("bx71_hw_sweep_product","bx71_hw_fft_q38","bx71_hw_dds_capture_i16",
                       "bx71_hw_rf_capture","bx71_hw_hdmi_set_test_pattern"):
            assert not hasattr(lib, symbol), symbol
        # Test float32 FFT + IFFT roundtrip across preview sizes
        for n in (256, 1024, 4096, 16384):
            src = (ctypes.c_float * (2 * n))()
            spec = (ctypes.c_float * (2 * n))()
            rec = (ctypes.c_float * (2 * n))()
            for i in range(n):
                src[2 * i] = math.cos(2 * math.pi * 17 * i / n) + 0.3 * math.sin(2 * math.pi * 53 * i / n)
                src[2 * i + 1] = 0.0
            assert lib.bx71_hw_fft_f32(hw, src, spec, n, 0) == 0
            assert lib.bx71_hw_fft_f32(hw, spec, rec, n, 1) == 0
            max_err = max(abs(rec[2 * i] - src[2 * i]) for i in range(n))
            assert max_err < 1e-4, f"FFT roundtrip error too high for N={n}: {max_err}"

        # Test RTA spectrum on coherent 0 dBFS sine wave (bin 64 of 4096)
        n = 4096
        tone = (ctypes.c_float * n)(*[math.sin(2 * math.pi * 64 * i / n) for i in range(n)])
        mags = (ctypes.c_float * (n // 2 + 1))()
        assert lib.bx71_hw_rta_spectrum_f32(hw, tone, mags, n) == 0
        assert abs(mags[64] - 0.0) < 0.02, f"Expected 0 dBFS peak, got {mags[64]}"
        assert mags[100] < -90.0, f"Expected low side-lobe floor, got {mags[100]}"

        # Test 50 MHz DDS 1 MHz digital loopback across all 4 waveforms
        assert (caps.caps_flags & 0x08) != 0, "Missing BX71_CAP_DDS_LOOPBACK"
        dds = Bx71DdsState()
        assert lib.bx71_hw_dds_config(hw, 0, 1_000_000.0, 1.0, 50_000_000, 0, ctypes.byref(dds)) == 0
        assert dds.pinc == 85899346, f"Expected PINC=85899346 for 1MHz/50MHz, got {dds.pinc}"
        assert dds.sample_div == 1 and dds.sample_rate_hz == 50_000_000
        cap_n = 2048
        raw = (ctypes.c_int32 * (cap_n*2))()
        info = (ctypes.c_uint64 * 4)()
        def capture():
            assert lib.bx71_hw_io_capture(hw,raw,cap_n,info)==0
            assert all(v==0 for v in raw[1::2])
            return [v/2**31 for v in raw[::2]]
        assert lib.bx71_hw_dds_is_enabled(hw) == 0
        assert not any(capture())
        assert lib.bx71_hw_dds_set_enabled(hw, 1) == 0
        f32_sig = (ctypes.c_float * cap_n)(*capture())
        mags_dds = (ctypes.c_float * (cap_n // 2 + 1))()
        assert lib.bx71_hw_rta_spectrum_f32(hw, f32_sig, mags_dds, cap_n) == 0
        peak_bin = max(range(1, cap_n // 2 + 1), key=lambda k: mags_dds[k])
        peak_hz = peak_bin * (50_000_000.0 / cap_n)
        assert abs(peak_hz - 1_000_000.0) < 30_000.0, f"1 MHz DDS peak drifted: {peak_hz} Hz"
        assert mags_dds[peak_bin] > -2.0, f"1 MHz Sine peak too low: {mags_dds[peak_bin]} dBFS"

        # Square wave @ 1 MHz must show strong 3rd harmonic at ~3 MHz (~-9.5 dB below f0)
        assert lib.bx71_hw_dds_config(hw, 1, 1_000_000.0, 0.8, 50_000_000, 0, ctypes.byref(dds)) == 0
        f32_sq = (ctypes.c_float * cap_n)(*capture())
        assert lib.bx71_hw_rta_spectrum_f32(hw, f32_sq, mags_dds, cap_n) == 0
        bin_f3 = round(3_000_000.0 / (50_000_000.0 / cap_n))
        assert mags_dds[bin_f3] > -15.0, f"Expected 3rd harmonic for 1 MHz square wave, got {mags_dds[bin_f3]} dBFS"

        # Triangle & Sawtooth smoke capture
        for wtype in (2, 3):
            assert lib.bx71_hw_dds_config(hw, wtype, 500_000.0, 0.75, 50_000_000, 0, ctypes.byref(dds)) == 0
            assert max(map(abs,capture()))>.45

        # Test 64-bit TDM Biquad IIR engine (Slot 0 = Butterworth LP8 @ 2 kHz, cross-block continuity + dual-slot TDM)
        assert not caps.caps_flags & 0x10, "Unexpected hardware filter"
        fs_bq = 48000.0
        k_lp = math.tan(math.pi * 2000.0 / fs_bq)
        kk_lp = k_lp * k_lp
        lp8_secs = (Bx71BiquadSection * 4)()
        for s in range(4):
            iq = 2.0 * math.cos((2 * s + 1) * math.pi / 16.0)
            norm = 1.0 / (1.0 + iq * k_lp + kk_lp)
            b = kk_lp * norm
            lp8_secs[s] = Bx71BiquadSection(b, 2.0 * b, b, 2.0 * (kk_lp - 1.0) * norm, (1.0 - iq * k_lp + kk_lp) * norm)
        assert lib.bx71_hw_biquad_load(hw, 0, lp8_secs, 4, 1.0, 1) == 0
        assert lib.bx71_hw_biquad_load(hw, 1, lp8_secs, 4, 0.5, 1) == 0

        bq_n = 1024
        bq_in = (ctypes.c_double * bq_n)(*[
            math.sin(2.0 * math.pi * 500.0 * i / fs_bq) + 0.5 * math.sin(2.0 * math.pi * 10000.0 * i / fs_bq)
            for i in range(bq_n)
        ])
        bq_full = (ctypes.c_double * bq_n)()
        assert lib.bx71_hw_biquad_process(hw, 0, bq_in, bq_full, bq_n) == 0

        # Reset and process in two chunks (300 + 724) -> must match single-shot bit-for-bit (< 1e-14)
        assert lib.bx71_hw_biquad_reset(hw, 0, 2) == 0
        bq_chunked = (ctypes.c_double * bq_n)()
        in_p2 = (ctypes.c_double * (bq_n - 300))(*[bq_in[300 + i] for i in range(bq_n - 300)])
        out_p2 = (ctypes.c_double * (bq_n - 300))()
        assert lib.bx71_hw_biquad_process(hw, 0, bq_in, bq_chunked, 300) == 0
        assert lib.bx71_hw_biquad_process(hw, 0, in_p2, out_p2, bq_n - 300) == 0
        for i in range(bq_n - 300):
            bq_chunked[300 + i] = out_p2[i]
        max_cb_err = max(abs(bq_chunked[i] - bq_full[i]) for i in range(bq_n))
        assert max_cb_err < 1e-14, f"Biquad cross-block state mismatch: {max_cb_err}"

        # Dual-slot planar TDM (Slot 0 gain=1.0, Slot 1 gain=0.5) in one call
        assert lib.bx71_hw_biquad_reset(hw, 0, 2) == 0
        tdm_in = (ctypes.c_double * (2 * bq_n))(*[bq_in[i % bq_n] for i in range(2 * bq_n)])
        tdm_out = (ctypes.c_double * (2 * bq_n))()
        assert lib.bx71_hw_biquad_process_tdm(hw, 0, 2, tdm_in, tdm_out, bq_n) == 0
        assert max(abs(tdm_out[i] - bq_full[i]) for i in range(bq_n)) < 1e-14
        assert max(abs(tdm_out[bq_n + i] - 0.5 * bq_full[i]) for i in range(bq_n)) < 1e-14

        print("[PASS] C ABI, paired Q31, CPU preview FFT, four generators, stateful biquads")
    finally:
        lib.bx71_hw_close(hw)


def local_rpc(sock, op, payload_obj):
    raw = (op + "\n" + json.dumps(payload_obj)).encode("utf-8")
    sock.sendall(struct.pack("<I", len(raw)) + raw)
    hdr = b""
    while len(hdr) < 4:
        chunk = sock.recv(4 - len(hdr))
        assert chunk, "Daemon closed connection"
        hdr += chunk
    size = struct.unpack("<I", hdr)[0]
    body = bytearray()
    while len(body) < size:
        chunk = sock.recv(size - len(body))
        assert chunk, "Truncated reply"
        body.extend(chunk)
    text = body.decode("utf-8")
    assert not text.startswith("!BX71ERROR"), f"Engine returned error: {text}"
    return json.loads(text)


def decode_f64(b64_str):
    raw = base64.b64decode(b64_str)
    return list(struct.unpack(f"<{len(raw)//8}d", raw))


def encode_f64(vals):
    return base64.b64encode(struct.pack(f"<{len(vals)}d", *vals)).decode("ascii")


def test_monitor_history(sock, port):
    # Compute selected DFT bins from the actual PCM, including the SIM gaps.
    def samples(frame):
        return decode_f64(frame["MonitorFsBase64"])

    def amplitude(data, k):
        omega = 2 * math.pi * k / len(data)
        tone = sum(x * complex(math.cos(i * omega), -math.sin(i * omega)) for i, x in enumerate(data))
        return abs(tone) * (2 if k else math.sqrt(2)) / len(data)

    cfg = {"Samples": 256, "BenchSpectrum": True, "MonitorPath": True, "Window": "Rectangular", "Averages": 3}
    power = 0
    with socket.create_connection(("127.0.0.1", port), timeout=5) as other:
        for i, gain in enumerate((.1, .2, .3, .4, .5), 1):
            local_rpc(sock, "dds_set", {"FrequencyHz": 781250, "Gain": gain, "SampleRateHz": 50000000})
            frame = local_rpc(sock, "dds_capture", cfg)
            count = min(i, 3)
            assert frame["AverageCount"] == count and frame["Averages"] == 3
            power += (amplitude(samples(frame), 4) ** 2 - power) / count
            expected = 10 * math.log10(power)
            assert abs(decode_f64(frame["SpectrumDbfsBase64"])[4] - expected) < 1e-4
            assert abs(frame["PeakDbfs"] - expected) < .01
            if i == 2:
                assert local_rpc(other, "dds_capture", cfg)["AverageCount"] == 1

    def capture(**changes):
        return local_rpc(sock, "dds_capture", {**cfg, **changes})

    assert capture(ResetAveraging=True)["AverageCount"] == 1
    assert capture(Window="Hann")["AverageCount"] == 1
    assert capture(Window="Hann")["AverageCount"] == 2
    assert capture(Window="Hann", Samples=512)["AverageCount"] == 1
    assert "SpectrumError" in capture(Averages=0)
    assert "SpectrumError" in capture(Averages=1001)
    assert "SpectrumError" in capture(Averages=2.5)

    # Independent direct form I over the concatenated record. A reset at a
    # block edge or swapped HP/LP memories changes the second block's DC.
    local_rpc(sock, "dds_set", {"FrequencyHz": 1345, "Gain": .7, "SampleRateHz": 100000})
    cfg.update(Channel=1, Overlay=True, TriggerData=True, HighPassHz=120, LowPassHz=4000, Averages=1)
    blocks = [capture(), capture(ResetAveraging=True), capture(Samples=512)]
    # 以同帧的滤波前原码为独立输入，不能再次滤波屏幕上已经处理过的 MonitorFs。
    data = [q[0]/2**31 for block in blocks for q in struct.iter_unpack("<i",base64.b64decode(block["TriggerQ31"]))]
    for order, high, hz in ((4, True, 120), (8, False, 4000)):
        k = math.tan(math.pi * hz / blocks[0]["SampleRateHz"])
        for section in range(order // 2):
            q = 2 * math.cos(math.pi * (2 * section + 1) / (2 * order))
            norm = 1 / (1 + q * k + k * k)
            b0 = norm if high else k * k * norm
            a1, a2 = 2 * (k * k - 1) * norm, (1 - q * k + k * k) * norm
            x1 = x2 = y1 = y2 = 0
            for j, x in enumerate(data):
                y = b0 * (x + (-2 if high else 2) * x1 + x2) - a1 * y1 - a2 * y2
                x2, x1, y2, y1 = x1, x, y1, y
                data[j] = y
    offset = 0
    for block in blocks:
        end = offset + block["SampleCount"]
        levels = decode_f64(block["SpectrumDbfsBase64"])
        for k in (0, 1, 3, 11):
            assert abs(10 ** (levels[k] / 20) - amplitude(data[offset:end], k)) < 1e-6
        offset = end
    assert capture(Averages=4)["AverageCount"] == 1
    assert capture(Averages=4)["AverageCount"] == 2
    assert capture(Averages=4, ResetMonitor=True)["AverageCount"] == 1
    assert capture(Averages=4, HighPassHz=200)["AverageCount"] == 1
    assert capture(Averages=4, Coupling="AC")["AverageCount"] == 1
    local_rpc(sock, "dds_enable", {"Enabled": False})
    local_rpc(sock, "dds_enable", {"Enabled": True})
    assert capture(Averages=4, Coupling="AC")["AverageCount"] == 1
    print("[PASS] Monitor power recurrence, isolated clients, filter continuity and resets")


def test_daemon():
    exe = BUILD_DIR / ("bx71_daemon.exe" if IS_WIN else "bx71_daemon")
    env = os.environ.copy()
    if IS_WIN:
        env["PATH"] = f"{BUILD_DIR};C:/msys64/mingw64/bin;" + env["PATH"]

    # 1. --caps CLI check
    res = subprocess.run([str(exe), "--mode", "sim", "--caps"], check=True, capture_output=True, text=True, env=env)
    caps = json.loads(res.stdout)
    assert caps["Engine"] == "bx71-linux-daemon"
    assert caps["ProtocolVersion"] == 3 and caps["PlVersion"] == "5.2.0" and caps["Capabilities"]["Tpdf32"]
    assert caps["Capabilities"]["BoardMeters"] and caps["Capabilities"]["DuplexQ31"]
    assert "hdmi_control" not in caps["Operations"]
    print("[PASS] bx71_daemon --caps")

    # 2. Local TCP protocol (mirrors Linux Unix Domain Socket for J3 panel)
    # A running desktop monitor can already own 17171. Keep test commands
    # isolated from that session and verify the binary we actually launched.
    port = int(os.environ.get("BX71_TEST_PORT", "0"))
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as probe:
        probe.bind(("127.0.0.1", port))
        port = probe.getsockname()[1]
    proc = subprocess.Popen([str(exe), "--mode", "sim", "--tcp", str(port)],
                            stderr=subprocess.PIPE, env=env)
    try:
        sock = None
        for _ in range(30):
            try:
                sock = socket.create_connection(("127.0.0.1", port), timeout=5.0)
                break
            except OSError:
                time.sleep(0.1)
        assert sock is not None, "Could not connect to bx71_daemon TCP server"
        with sock:
            assert proc.poll() is None and local_rpc(sock, "capabilities", {}) == caps
            st = local_rpc(sock, "status", {})
            assert st["Running"] is False

            # Real-time RTA FFT via local protocol
            n = 2048
            fs = 48000.0
            bin_idx = 43  # ~1007.8 Hz
            sig = [0.5 * math.sin(2 * math.pi * bin_idx * i / n) for i in range(n)]
            rta = local_rpc(sock, "rta_fft", {"SampleRate": fs, "SamplesQ31":[round(x*2**31) for x in sig]})
            assert rta["SpectrumBackend"]=="CPU-FP64"
            mags = decode_f64(rta["MagnitudeDbfs"])
            assert abs(mags[bin_idx] - (-6.0206)) < 0.05, f"Expected -6.02 dBFS, got {mags[bin_idx]}"

            # Full prepare -> measure Log Chirp loopback with 12-sample delay & -6 dB attenuation
            cfg = {
                "ChirpType": 1,
                "StartFrequencyHz": 100.0,
                "StopFrequencyHz": 8000.0,
                "DurationSeconds": 0.35,
                "LevelDbfs": -20.0,
                "PhaseMode": 3,
                "OutputPoints": 81,
                "InputFullScaleVoltageVrms": 2.0,
                "OutputFullScaleVoltageVrms": 2.0,
                "Channels": {
                    "TrackFirst": True, "LevelCh2Dbfs": -20.0, "DcCh1": 0.0, "DcCh2": 0.0,
                    "EqMode": 0, "EqTable": None
                },
                "Pilot": {"Enabled": False}
            }
            prepare_args = {
                "Config": cfg, "OutputRate": 48000, "InputRate": 48000,
                "OutputCh1": True, "OutputCh2": True, "ExportWav": False
            }
            prep = local_rpc(sock, "prepare", prepare_args)
            assert local_rpc(sock, "prepare\r", prepare_args) == prep
            ref = decode_f64(prep["Reference"]["Left"])
            rec_ch2 = [0.0] * 12 + [v * 0.5 for v in ref]
            meas = local_rpc(sock, "measure", {
                "Config": cfg,
                "SampleRate": 48000,
                "Primary": {
                    "Recorded": encode_f64(ref), "Reference": encode_f64(ref),
                    "SourceDescription": "Ch1", "Right": False, "InputGainDb": 0.0
                },
                "Secondary": {
                    "Recorded": encode_f64(rec_ch2), "Reference": encode_f64(ref),
                    "SourceDescription": "Ch2", "Right": True, "InputGainDb": 0.0
                },
                "Presentation": {"SelectedRight": False, "OpenLoop": False, "ExcessMinHz": 100.0, "ExcessMaxHz": 8000.0}
            })
            assert meas["Primary"]["EstimatedDelaySamples"] == 0
            assert meas["Secondary"]["EstimatedDelaySamples"] == 12
            mid_gain = meas["Secondary"]["ResponsePoints"][40]["Ch1GainDb"]
            assert abs(mid_gain - (-6.0206)) < 0.01, f"Unexpected Ch2 gain: {mid_gain}"

            # Configuration must never turn on the separate scope generator.
            dds_cfg = local_rpc(sock, "dds_set", {
                "Wave": "SINE", "FrequencyHz": 1000000.0, "Gain": 0.9, "SampleRateHz": 50000000, "LoopbackSel": 0
            })
            assert dds_cfg["Ok"] is True and dds_cfg["Pinc"] == 85899346
            assert local_rpc(sock, "dds_status", {})["Enabled"] is False
            assert local_rpc(sock, "dds_enable", {"Enabled": True})["Enabled"] is True
            dds_cap = local_rpc(sock, "dds_capture", {"Samples": 2048, "IncludeSpectrum": True})
            assert dds_cap["SampleCount"] == 2048 and len(base64.b64decode(dds_cap["SamplesI16Base64"])) == 4096
            assert "SpectrumDbfsBase64" in dds_cap
            assert dds_cap["SpectrumBackend"]=="CPU-FP64" and dds_cap["Meters"]["RmsFs"]>0

            # 32K 监视流与 RTA 共用双精度频谱。
            assert caps["Limits"]["BenchSpectrumMaxSamples"] == 32768
            local_rpc(sock, "dds_set", {"FrequencyHz": 100000, "SampleRateHz": 50000000, "Gain": 0.8})
            bench = local_rpc(sock, "dds_capture", {"BenchSpectrum": True})
            assert bench["Window"] == "AP-Equiripple" and bench["SampleCount"] == 32768
            assert len(base64.b64decode(bench["SamplesI16Base64"])) == 65536
            levels = decode_f64(bench["SpectrumDbfsBase64"])
            assert len(levels) == 16385 and bench["BinHz"] == 50000000 / 32768
            assert levels.index(max(levels)) == 66
            assert abs(bench["PeakHz"] - 100000) < 2
            assert abs(bench["PeakDbfs"] - 20 * math.log10(0.8)) < 0.01

            # A constant segment of a very slow square tests digital DC scaling.
            local_rpc(sock, "dds_set", {"Wave": "SQUARE", "FrequencyHz": 0.1, "Gain": 0.5})
            dc = local_rpc(sock, "dds_capture", {"BenchSpectrum": True, "Samples": 8192})
            raw = struct.unpack("<8192h", base64.b64decode(dc["SamplesI16Base64"]))
            assert min(raw) == max(raw)
            expected_dc = 20 * math.log10(math.sqrt(2) * abs(raw[0]) / 32768)
            assert abs(decode_f64(dc["SpectrumDbfsBase64"])[0] - expected_dc) < 0.001

            assert caps["Capabilities"]["BenchSpectrumOptions"]
            # A real AC input has a charging transient, even on a constant block.
            ac = {"BenchSpectrum": True, "MonitorPath": True, "Samples": 8192,
                  "Coupling": "AC", "BandwidthHz": 20000}
            a, b = [local_rpc(sock, "dds_capture", ac) for _ in range(2)]
            assert a["SampleRateHz"] == 80000 and b["FilterContinued"]
            assert abs(decode_f64(a["MonitorFsBase64"])[0]) > .49
            import cmath
            v = math.asinh(1 / math.sqrt(10**.0002 - 1)) / 2
            pole = cmath.exp((2*math.pi*20/80000) * math.sqrt(2) / complex(-math.sinh(v), math.cosh(v)))
            u = v1 = y = z = 0.
            for frame in (a, b):
                for code, actual in zip(struct.unpack("<8192h", base64.b64decode(frame["SamplesI16Base64"])),
                                        decode_f64(frame["MonitorFsBase64"])):
                    x = code / 32768.
                    predicted = abs(1+pole)**2/4*(x - 2*u + v1) + 2*pole.real*y - abs(pole)**2*z
                    assert abs(predicted - actual) < 1e-7
                    u, v1, y, z = x, u, predicted, y
            # 旧手动采样率不能影响 Full。全带与窄带反复切换时同时核对时基和频格。
            local_rpc(sock,"io_set",{"SampleRateHz":400000})
            for bw,rate in [(20000,80000),(0,50000000),(100000,400000),(25000000,50000000),
                            (1000000,4166667),(40000,160256),(5000000,25000000),(10000000,50000000),(0,50000000)]:
                web=local_rpc(sock,"io_capture",{"Samples":256,"BandwidthHz":bw,"BenchSpectrum":True})
                assert web["SampleRateHz"]==rate and web["Spectra"][0]["BinHz"]==rate/256
                probe=local_rpc(sock,"dds_capture",{**ac,"Coupling":"DC","BandwidthHz":bw})
                assert probe["ManualRateHz"]==400000 and probe["SampleRateHz"]==rate,(bw,probe["SampleRateHz"])
                assert abs(probe["BinHz"]-rate/8192)<1e-8
                assert probe["BandwidthHz"]==(bw or 25000000)
            muted = local_rpc(sock, "dds_capture", {**ac,"Coupling":"GND","BandwidthHz":0})
            assert muted["SampleRateHz"] == 50000000 and any(base64.b64decode(muted["SamplesI16Base64"]))
            assert muted["SpectrumBackend"]=="CPU-FP64" and max(decode_f64(muted["SpectrumDbfsBase64"])) == -600.
            for invalid in ({"HighPassType":2}, {"LowPassType":3}, {"LowPassType":1,"LowPassHz":1234},
                            {"LowPassHz":21000,"BandwidthHz":20000}):
                assert "SpectrumError" in local_rpc(sock, "dds_capture", {**ac,**invalid})

            local_rpc(sock, "dds_set", {"FrequencyHz": 781250, "SampleRateHz": 50000000, "Gain": 0.5})
            for window in ("AP-Equiripple", "Hann", "Blackman-Harris AP", "Blackman-Harris", "Flat Top", "Rectangular"):
                cfg = {"BenchSpectrum": True, "Samples": 4096, "Window": window}
                capture = local_rpc(sock, "dds_capture", cfg)
                bins = decode_f64(capture["SpectrumDbfsBase64"])
                assert capture["Window"] == window and len(bins) == 2049
                assert 1 <= capture["EnbwHz"] / capture["BinHz"] < 4
                if window in ("Hann", "Rectangular"):
                    assert abs(capture["EnbwHz"] / capture["BinHz"] - (1.5 if window=="Hann" else 1)) < 1e-10
                assert abs(bins[64] + 6.0206) < 0.02, (window, bins[64])
                if window == "Rectangular":
                    assert bins[63] < -95
                else:
                    assert bins[63] > -18
            # The panel connection must survive short-lived monitor clients.
            for _ in range(6):
                with socket.create_connection(("127.0.0.1", port), timeout=5) as other:
                    assert local_rpc(other, "dds_capture", {"BenchSpectrum": True})["SampleCount"] == 32768
                frame = local_rpc(sock, "dds_capture", {"BenchSpectrum": True, "Samples": 4096, "Window": "Hann"})
                assert frame["SampleCount"] == 4096 and frame["Window"] == "Hann"
            for cutoff in ({"HighPassHz": 3000000}, {"LowPassHz": 100000}):
                result = local_rpc(sock, "dds_capture", {"BenchSpectrum": True, "Samples": 4096, **cutoff})
                assert decode_f64(result["SpectrumDbfsBase64"])[64] < -48
            invalid = local_rpc(sock, "dds_capture", {"BenchSpectrum": True, "HighPassHz": 1000, "LowPassHz": 500})
            assert "SpectrumError" in invalid and "SamplesI16Base64" in invalid
            print("[PASS] Bench channel coupling, filters and six calibrated windows")
            assert caps["Capabilities"]["BenchMonitorHistory"]
            test_monitor_history(sock, port)

            # The low-rate monitor must complete within the hardware DMA deadline.
            local_rpc(sock, "dds_set", {"FrequencyHz": 123, "SampleRateHz": 1000, "Gain": 0.0})
            silent = local_rpc(sock, "dds_capture", {"BenchSpectrum": True, "Samples": 32768})
            assert silent["SampleCount"] == 512 and silent["BinHz"] == 1000 / 512
            assert silent["PeakHz"] is None and silent["PeakDbfs"] is None
            assert decode_f64(silent["SpectrumDbfsBase64"]) == [-600.0] * 257
            preview = local_rpc(sock,"dds_capture",{"BenchSpectrum":True,"Samples":32768,"Precision":"Preview"})
            assert decode_f64(preview["SpectrumDbfsBase64"]) == [-180.] * 257
            print("[PASS] Bench FFT 32K real spectrum, peak interpolation, digital DC and low-rate silence")

            assert local_rpc(sock, "dds_enable", {"Enabled": False})["Enabled"] is False
            job = local_rpc(sock, "rf_begin", {"Mode":"transfer","StartHz":0.1,
                            "StopHz":25000000,"Points":81,"Dut":"delay8"})
            for _ in range(300):
                result = local_rpc(sock, "rf_poll", {"JobId": job["JobId"]})
                if result["State"] != "running":
                    break
                time.sleep(.01)
            assert result["State"] == "done", result
            full = result["Result"]
            assert full["SampleRateHz"] is None and len(full["Bands"]) > 1
            assert full["Points"][0]["FrequencyHz"] < .2
            assert full["Points"][-1]["FrequencyHz"] == 25000000
            assert local_rpc(sock, "dds_status", {})["Enabled"] is False

            # Test TDM Biquad RPC (APx 6th-order 1 kHz THD+N Notch suppressing 1 kHz while passing 3 kHz)
            n_bq = 1024
            tone_1k_3k = [
                1.0 * math.sin(2.0 * math.pi * 1000.0 * i / 48000.0)
                + 0.01 * math.sin(2.0 * math.pi * 3000.0 * i / 48000.0)
                for i in range(n_bq)
            ]
            bq_res = local_rpc(sock, "biquad_filter", {
                "Slot": 2, "Preset": "apx_notch", "CenterHz": 1000.0,
                "SampleRateHz": 48000.0, "ResetState": True,
                "Samples": encode_f64(tone_1k_3k)
            })
            bq_wave = decode_f64(bq_res["OutputBase64"])
            tail_rms = math.sqrt(sum(v * v for v in bq_wave[-256:]) / 256.0)
            expected_3k = 0.01 / math.sqrt(2.0)
            assert abs(tail_rms - expected_3k) < 0.002, f"Notch RPC tail RMS unexpected: {tail_rms}"

            # Verify live action trace recorded RX_CMD, FILTER, DDS_CFG, and DONE events
            tr = local_rpc(sock, "trace", {"SinceSeq": 0})
            stages = [ev["Stage"] for ev in tr["Events"]]
            for expected_stage in ("BOOT", "RX_CMD", "FILTER", "DDS_CFG", "DONE"):
                assert expected_stage in stages, f"Missing trace stage {expected_stage} in {stages}"
            print(f"[PASS] bx71_daemon local protocol (RTA={mags[bin_idx]:.3f} dBFS, Ch2 delay=12, gain={mid_gain:.4f} dB, trace_events={len(stages)})")
            for ev in tr["Events"]:
                print(f"       [{ev['TimeMs']:6d} ms] #{ev['Seq']:<3d} {ev['Stage']:<7s} {ev['Summary']}")
    finally:
        proc.terminate()
        proc.wait(timeout=5)

if __name__ == "__main__":
    test_libbx71_hw()
    test_daemon()
    print("ALL LINUX STACK TESTS PASSED.")
