"""在交付前匹配板上运行的 ELF、共享库、归档的硬件平台和测量证据。"""
import argparse
import hashlib
import json
from pathlib import Path
from zipfile import ZipFile, ZIP_DEFLATED

def check_bit(bit, image):
    # Bootgen swaps bytes per 32-bit word and appends one word of padding.
    payload = bit.index(bytes.fromhex("aa995566")) - image.index(bytes.fromhex("665599aa"))
    if payload < 0 or len(bit) - payload != len(image) - 4 or any(
            bit[payload+k::4] != image[3-k:-4:4] for k in range(4)):
        raise ValueError("FPGA Manager image does not match the implemented bitstream")



def sha(data):
    return hashlib.sha256(data).hexdigest()


def read(file):
    return json.loads(file.read_bytes())


def require(test, reason):
    if not test:
        raise ValueError(reason)


def package(work, output):
    root = Path(__file__).resolve().parents[2]
    pl = work / "design/pl"
    evidence = work / "verified"
    manifest = read(work / "current-manifest.json")
    summary = read(evidence / "summary.json")
    caps = read(work / "current-caps.json")
    require(caps["EngineVersion"] == "5.2.0" and caps["PlVersion"] == "5.2.0" and caps["ProtocolVersion"] == 3
            and caps["Capabilities"]["Tpdf32"] and not caps["SimulatedHardware"], "Wrong board, engine or protocol")
    require(summary["usb"]["records"] >= 512 and summary["usb"]["fp64_peak_lsb"] < .01,
            "Incomplete USB verification")
    require(summary["matrix_points"] == 2124 and summary["max_gain_delta_db"] == 0
            and summary["max_phase_delta_deg"] == 0, "Board comparison failed")
    for name in ["ap71037", "ap7640319", "archive", "arm-archive"]:
        report = read(evidence / name / "report.json")
        require(not report["failed"] and not any(report.get("processes", {}).values()), name)
        if name.startswith("ap"):
            require(len(report["results"]) == report["case_count"] == 146, name)
        else:
            require(sum(map(len, report["results"].values())) == 27, name)
        if name == "arm-archive":
            require(report["daemon_sha256"] == manifest["bx71_daemon"], "ARM replay mismatch")
    require(not read(evidence / "oracle.json")["Failures"], "Replay oracle failed")
    require("All user specified timing constraints are met." in (pl / "timing_summary.rpt").read_text()
            and "VIOLATED" not in (pl / "bus_skew.rpt").read_text(), "Routed timing failed")
    raw = (pl / "bx71_linux.bit").read_bytes()
    check_bit(raw, (pl / "bx71_linux.bit.bin").read_bytes())
    with ZipFile(pl / "bx71_linux.xsa") as xsa:
        bit, = [entry for entry in xsa.namelist() if entry.endswith(".bit")]
        require(xsa.read(bit) == raw, "XSA image differs from board build")

    files = {}
    for key in ("bx71_daemon", "libbx71_hw.so", "bx71_linux.bit", "bx71_linux.bit.bin", "bx71_linux.xsa"):
        file = (pl if key.startswith("bx71_linux.") else work / "arm") / key
        require(sha(file.read_bytes()) == manifest[key], key)
        files[("pl/" if key.endswith((".bit", ".xsa")) else "runtime/") + key] = file
    panel = work / "panel/bin/lvgl_simulator"
    require(sha(panel.read_bytes()) == manifest["lvgl_simulator"], "Panel mismatch")
    files["runtime/lvgl_simulator"] = panel
    launcher = root / "linux/scripts/try_board.sh"
    require(launcher.read_bytes() == (work / "try_board.sh").read_bytes(), "Changed launcher")
    files["runtime/try_board.sh"] = launcher
    files["runtime/SHA256SUMS"] = work / "SHA256SUMS"
    for line in files["runtime/SHA256SUMS"].read_text().splitlines():
        digest, file = line.split("  ",1)
        require(sha(files["runtime/" + file].read_bytes()) == digest, file)
    for key, digest in manifest["responses"].items():
        require(sha((work / key).read_bytes()) == digest, key)
        files["verification/board/" + key] = work / key
    require(sha((work / "current.log").read_bytes()) == manifest["trialLog"], "Trial log mismatch")
    for name in ("current.log", "current-manifest.json"):
        files["verification/board/" + name] = work / name
    for name in ("utilization.rpt","timing_summary.rpt","bus_skew.rpt","modules.rpt","route.rpt"):
        files["pl/" + name] = pl / name
    # 只取当前源码，测试日志、历史压缩包和仿真器依赖不参与编译或运行。
    for folder in ("hardware/linux_pl", "linux", "web"):
        for file in (root / folder).rglob("*"):
            rel = file.relative_to(root)
            if file.is_file() and not set(rel.parts) & {"bin","obj","node_modules","__pycache__","build",".Xil"}:
                files[rel.as_posix()] = file
    files["hardware/bx71_020_ps.tcl"] = root / "hardware/bx71_020_ps.tcl"
    for name,digest in read(evidence / "sources.json").items():
        require(sha(files[name].read_bytes()) == digest, "Source drift: " + name)
    for file in evidence.rglob("*"):
        if file.is_file():
            files["verification/" + file.relative_to(evidence).as_posix()] = file

    sums = {}
    output.parent.mkdir(exist_ok=True,parents=True)
    with ZipFile(output,"x",compression=ZIP_DEFLATED,compresslevel=6) as z:
        for name,path in sorted(files.items()):
            data=path.read_bytes()
            sums[name]=sha(data)
            z.writestr(name,data)
        z.writestr("SHA256SUMS","".join(f"{digest}  {name}\n" for name,digest in sums.items()))
    with ZipFile(output) as z:
        require(not z.testzip() and all(sha(z.read(k))==v for k,v in sums.items()), "Verification failed")
    digest=sha(output.read_bytes())
    output.with_suffix(".zip.sha256").write_text(f"{digest}  {output.name}\n",encoding="ascii",newline="\n")
    print(output, len(files)+1, digest)


if __name__ == "__main__":
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument("work", type=Path)
    parser.add_argument("output", type=Path)
    package(**vars(parser.parse_args()))
