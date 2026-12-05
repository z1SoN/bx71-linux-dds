#!/usr/bin/env python3
"""Live action monitor for bx71_daemon (shows every AP Remix / local UI sweep step & filter call).

Usage:
    python3 linux/scripts/monitor.py --unix /run/bx71/engine.sock
    python3 linux/scripts/monitor.py --tcp 127.0.0.1:17171
"""
import argparse
import json
import socket
import struct
import sys
import time


def connect(args):
    if args.unix:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(args.unix)
        return s
    host, _, port = args.tcp.partition(":")
    return socket.create_connection((host or "127.0.0.1", int(port or "17171")), timeout=5.0)


def rpc(sock, op, payload):
    raw = (op + "\n" + json.dumps(payload)).encode("utf-8")
    sock.sendall(struct.pack("<I", len(raw)) + raw)
    hdr = b""
    while len(hdr) < 4:
        chunk = sock.recv(4 - len(hdr))
        if not chunk:
            raise ConnectionError("Daemon disconnected")
        hdr += chunk
    size = struct.unpack("<I", hdr)[0]
    body = bytearray()
    while len(body) < size:
        chunk = sock.recv(size - len(body))
        if not chunk:
            raise ConnectionError("Truncated response")
        body.extend(chunk)
    return json.loads(body.decode("utf-8"))


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--unix", default="", help="Linux Unix socket path (e.g. /run/bx71/engine.sock)")
    p.add_argument("--tcp", default="127.0.0.1:17171", help="TCP host:port")
    p.add_argument("--interval", type=float, default=0.15, help="Poll interval seconds")
    args = p.parse_args()

    since = 0
    print("Connecting to bx71_daemon...", flush=True)
    while True:
        try:
            with connect(args) as sock:
                caps = rpc(sock, "capabilities", {})
                print(
                    f"Connected: {caps['Engine']} v{caps['EngineVersion']} | "
                    f"PL={caps['PlVersion']} | FFT={caps['FftBackend']} | "
                    f"HW={'SIM' if caps['SimulatedHardware'] else 'REAL-PL'}",
                    flush=True,
                )
                print("-" * 78, flush=True)
                while True:
                    res = rpc(sock, "trace", {"SinceSeq": since})
                    for ev in res.get("Events", []):
                        since = max(since, int(ev["Seq"]))
                        print(
                            f"[{ev['TimeMs']:8d} ms] #{ev['Seq']:<4d} {ev['Stage']:<8s} {ev['Summary']}",
                            flush=True,
                        )
                    time.sleep(args.interval)
        except KeyboardInterrupt:
            print("\nMonitor stopped.")
            return 0
        except OSError as exc:
            print(f"Waiting for daemon ({exc})...", flush=True)
            time.sleep(1.0)


if __name__ == "__main__":
    sys.exit(main())
