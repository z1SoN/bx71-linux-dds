"""End-to-end verification for libbx71_hw (C ABI) and bx71_daemon (local TCP & BXS1 stdio)."""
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
BUILD_DIR = REPO / "build/linux-stack-host"
IS_WIN = os.name == "nt"


class Bx71HwCaps(ctypes.Structure):
    _fields_ = [
        ("magic", ctypes.c_uint32),
        ("pl_version", ctypes.c_uint32),
        ("caps_flags", ctypes.c_uint32),
        ("max_sweep_rows", ctypes.c_uint32),
        ("min_xfft_points", ctypes.c_uint32),
        ("max_xfft_points", ctypes.c_uint32),
        ("hdmi_locked", ctypes.c_uint32),
        ("hdmi_test_pattern", ctypes.c_uint32),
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


def test_libbx71_hw():
    lib_path = BUILD_DIR / ("bx71_hw.dll" if IS_WIN else "libbx71_hw.so")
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
    lib.bx71_hw_sweep_product.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_double),
        ctypes.POINTER(ctypes.c_double),
        ctypes.c_uint32,
    ]
    lib.bx71_hw_sweep_product.restype = ctypes.c_int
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
    lib.bx71_hw_hdmi_set_test_pattern.argtypes = [ctypes.c_void_p, ctypes.c_int]
    lib.bx71_hw_hdmi_set_test_pattern.restype = ctypes.c_int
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
    lib.bx71_hw_dds_capture_i16.argtypes = [
        ctypes.c_void_p,
        ctypes.POINTER(ctypes.c_int16),
        ctypes.c_uint32,
    ]
    lib.bx71_hw_dds_capture_i16.restype = ctypes.c_int

    hw = lib.bx71_hw_open(2)  # BX71_HW_MODE_SIM
    assert hw, "bx71_hw_open(SIM) failed"
    try:
        caps = Bx71HwCaps()
        assert lib.bx71_hw_get_caps(hw, ctypes.byref(caps)) == 0
        assert caps.magic == 0x42583732, hex(caps.magic)
        assert caps.max_xfft_points == 16384
        assert caps.hdmi_test_pattern == 1

        # Toggle HDMI test pattern off and verify readback
        assert lib.bx71_hw_hdmi_set_test_pattern(hw, 0) == 0
        assert lib.bx71_hw_get_caps(hw, ctypes.byref(caps)) == 0
        assert caps.hdmi_test_pattern == 0

        # Test sweep_product auto-chunking across > 32768 rows
        rows = 35000
        inp = (ctypes.c_double * (4 * rows))()
        out = (ctypes.c_double * (2 * rows))()
        for i in range(rows):
            inp[4 * i + 0] = (i % 13) * 0.5 - 3.0
            inp[4 * i + 1] = (i % 7) * 0.25 - 0.75
            inp[4 * i + 2] = 0.75
            inp[4 * i + 3] = -0.25
        assert lib.bx71_hw_sweep_product(hw, inp, out, rows) == 0
        for i in (0, 123, 32767, 32768, rows - 1):
            yr, yi, ir, ii = inp[4 * i : 4 * i + 4]
            assert abs(out[2 * i] - (yr * ir - yi * ii)) < 1e-15
            assert abs(out[2 * i + 1] - (yr * ii + yi * ir)) < 1e-15

        # Test float32 FFT + IFFT roundtrip across supported xfft sizes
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
        raw_i16 = (ctypes.c_int16 * cap_n)()
        assert lib.bx71_hw_dds_capture_i16(hw, raw_i16, cap_n) == 0
        f32_sig = (ctypes.c_float * cap_n)(*[raw_i16[i] / 32768.0 for i in range(cap_n)])
        mags_dds = (ctypes.c_float * (cap_n // 2 + 1))()
        assert lib.bx71_hw_rta_spectrum_f32(hw, f32_sig, mags_dds, cap_n) == 0
        peak_bin = max(range(1, cap_n // 2 + 1), key=lambda k: mags_dds[k])
        peak_hz = peak_bin * (50_000_000.0 / cap_n)
        assert abs(peak_hz - 1_000_000.0) < 30_000.0, f"1 MHz DDS peak drifted: {peak_hz} Hz"
        assert mags_dds[peak_bin] > -2.0, f"1 MHz Sine peak too low: {mags_dds[peak_bin]} dBFS"

        # Square wave @ 1 MHz must show strong 3rd harmonic at ~3 MHz (~-9.5 dB below f0)
        assert lib.bx71_hw_dds_config(hw, 1, 1_000_000.0, 0.8, 50_000_000, 0, ctypes.byref(dds)) == 0
        assert lib.bx71_hw_dds_capture_i16(hw, raw_i16, cap_n) == 0
        f32_sq = (ctypes.c_float * cap_n)(*[raw_i16[i] / 32768.0 for i in range(cap_n)])
        assert lib.bx71_hw_rta_spectrum_f32(hw, f32_sq, mags_dds, cap_n) == 0
        bin_f3 = round(3_000_000.0 / (50_000_000.0 / cap_n))
        assert mags_dds[bin_f3] > -15.0, f"Expected 3rd harmonic for 1 MHz square wave, got {mags_dds[bin_f3]} dBFS"

        # Triangle & Sawtooth smoke capture
        for wtype in (2, 3):
            assert lib.bx71_hw_dds_config(hw, wtype, 500_000.0, 0.75, 50_000_000, 0, ctypes.byref(dds)) == 0
            assert lib.bx71_hw_dds_capture_i16(hw, raw_i16, cap_n) == 0
            assert max(abs(raw_i16[i]) for i in range(cap_n)) > 15000

        print("[PASS] libbx71_hw C ABI (caps, HDMI mux, 35k chunked product, xfft 256..16384, RTA, 1MHz DDS 4-wave)")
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


def encode_f32(vals):
    return base64.b64encode(struct.pack(f"<{len(vals)}f", *vals)).decode("ascii")


def test_daemon():
    exe = BUILD_DIR / ("bx71_daemon.exe" if IS_WIN else "bx71_daemon")
    env = os.environ.copy()
    if IS_WIN:
        env["PATH"] = f"{BUILD_DIR};C:/msys64/mingw64/bin;" + env["PATH"]

    # 1. --caps CLI check
    res = subprocess.run([str(exe), "--mode", "sim", "--caps"], check=True, capture_output=True, text=True, env=env)
    caps = json.loads(res.stdout)
    assert caps["Engine"] == "bx71-linux-daemon"
    assert caps["ProtocolVersion"] == 2
    assert caps["Capabilities"]["StreamingXfftF32Ip"] is True
    assert caps["Capabilities"]["HdmiVdmaDisplay"] is True
    print("[PASS] bx71_daemon --caps")

    # 2. Local TCP protocol (mirrors Linux Unix Domain Socket for local HDMI UI)
    port = 17171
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
            st = local_rpc(sock, "status", {})
            assert st["Running"] is False

            hdmi = local_rpc(sock, "hdmi_control", {"TestPattern": False})
            assert hdmi["Ok"] is True and hdmi["TestPatternEnabled"] is False

            # Real-time RTA FFT via local protocol
            n = 2048
            fs = 48000.0
            bin_idx = 43  # ~1007.8 Hz
            sig = [0.5 * math.sin(2 * math.pi * bin_idx * i / n) for i in range(n)]
            rta = local_rpc(sock, "rta_fft", {"SampleRate": fs, "Samples": encode_f32(sig)})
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
            prep = local_rpc(sock, "prepare", {
                "Config": cfg, "OutputRate": 48000, "InputRate": 48000,
                "OutputCh1": True, "OutputCh2": True, "ExportWav": False
            })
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

            # Test DDS 1 MHz RPCs (dds_set -> dds_capture) and sweep_loopback RPC
            dds_cfg = local_rpc(sock, "dds_set", {
                "Wave": "SINE", "FrequencyHz": 1000000.0, "Gain": 0.9, "SampleRateHz": 50000000, "LoopbackSel": 0
            })
            assert dds_cfg["Ok"] is True and dds_cfg["Pinc"] == 85899346
            dds_cap = local_rpc(sock, "dds_capture", {"Samples": 2048, "IncludeSpectrum": True})
            assert dds_cap["SampleCount"] == 2048 and len(base64.b64decode(dds_cap["SamplesI16Base64"])) == 4096
            assert "SpectrumDbfsBase64" in dds_cap

            sw_lb = local_rpc(sock, "sweep_loopback", {
                "ChirpType": 1, "StartFrequencyHz": 100.0, "StopFrequencyHz": 8000.0,
                "DurationSeconds": 0.3, "LevelDbfs": -20.0, "SampleRate": 48000,
                "OutputPoints": 81, "Ch2DelaySamples": 15, "Ch2GainDb": -6.0
            })
            assert sw_lb["Primary"]["EstimatedDelaySamples"] == 0
            assert sw_lb["Secondary"]["EstimatedDelaySamples"] == 15

            # Verify live action trace recorded RX_CMD, PL_FFT, PL_IP, DDS_CFG, and DONE events
            tr = local_rpc(sock, "trace", {"SinceSeq": 0})
            stages = [ev["Stage"] for ev in tr["Events"]]
            for expected_stage in ("BOOT", "PL_FFT", "RX_CMD", "PL_IP", "DDS_CFG", "DONE"):
                assert expected_stage in stages, f"Missing trace stage {expected_stage} in {stages}"
            print(f"[PASS] bx71_daemon local protocol (RTA={mags[bin_idx]:.3f} dBFS, Ch2 delay=12, gain={mid_gain:.4f} dB, trace_events={len(stages)})")
            for ev in tr["Events"]:
                print(f"       [{ev['TimeMs']:6d} ms] #{ev['Seq']:<3d} {ev['Stage']:<7s} {ev['Summary']}")
    finally:
        proc.terminate()
        proc.wait(timeout=5)

    # 3. Legacy BXS1 --stdio framing check
    bxs = subprocess.Popen([str(exe), "--mode", "sim", "--stdio"],
                           stdin=subprocess.PIPE, stdout=subprocess.PIPE, env=env)
    try:
        payload = b"capabilities\n{}"
        hdr_struct = struct.Struct("<4sHHIIII")

        def xfer(op, req_id, count, body=b""):
            bxs.stdin.write(hdr_struct.pack(b"BXS1", 1, op, req_id, count, len(body), 0) + body)
            bxs.stdin.flush()
            rh = bxs.stdout.read(24)
            magic, ver, rop, rid, rcnt, rlen, st = hdr_struct.unpack(rh)
            rb = bxs.stdout.read(rlen) if rlen else b""
            assert magic == b"BXS1" and ver == 1 and rop == (op | 0x8000) and st == 0
            return rb

        xfer(2, 42, len(payload))
        xfer(3, 42, 0, payload)
        sz = struct.unpack("<I", xfer(4, 42, 0))[0]
        reply = json.loads(xfer(5, 42, 0, struct.pack("<I", sz)).decode("utf-8"))
        assert reply["Engine"] == "bx71-linux-daemon"
        print("[PASS] bx71_daemon --stdio BXS1 backward compatibility")
    finally:
        bxs.stdin.close()
        bxs.wait(timeout=5)


if __name__ == "__main__":
    test_libbx71_hw()
    test_daemon()
    print("ALL LINUX STACK TESTS PASSED.")
