"""Build libbx71_hw and bx71_daemon directly with GCC/MinGW (no CMake required).

Supports both Windows (MinGW64 for host testing) and Linux (native or ARM cross-compiler).
Usage:
    python linux/scripts/build_host.py [--cc gcc] [--cxx g++] [--fftw3]
"""
from concurrent.futures import ThreadPoolExecutor
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import sys


def find_tool(explicit, defaults):
    if explicit:
        return explicit
    for candidate in defaults:
        found = shutil.which(candidate)
        if found:
            return found
        if Path(candidate).is_file():
            return candidate
    return None


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--cc", default=os.environ.get("CC", ""))
    parser.add_argument("--cxx", default=os.environ.get("CXX", ""))
    parser.add_argument("--fftw3", action="store_true", help="Link FFTW3 for double FFT acceleration")
    parser.add_argument("--out", default="")
    args = parser.parse_args()

    repo = Path(__file__).resolve().parents[2]
    linux_dir = repo / "linux"
    dsp_dir = linux_dir / "dsp"
    is_win = os.name == "nt"

    cc = find_tool(args.cc, ["gcc", "C:/msys64/mingw64/bin/gcc.exe"])
    cxx = find_tool(args.cxx, ["g++", "C:/msys64/mingw64/bin/g++.exe"])
    if not cc or not cxx:
        sys.exit("Could not find C/C++ compiler. Set --cc/--cxx or install GCC / MSYS2 MinGW64.")

    out_dir = Path(args.out) if args.out else (repo / "build/linux-stack-host")
    obj_dir = out_dir / "obj"
    obj_dir.mkdir(parents=True, exist_ok=True)

    env = os.environ.copy()
    env["PATH"] = str(Path(cxx).parent) + os.pathsep + env["PATH"]

    common_flags = ["-O2", "-ffp-contract=off", "-Wall", "-Wextra"]
    if not is_win:
        common_flags.append("-fPIC")

    # 1. Build libbx71_hw shared library
    hw_srcs = [
        linux_dir / "libbx71_hw/src/bx71_hw.c",
        linux_dir / "libbx71_hw/src/bx71_hw_sim.c",
        linux_dir / "libbx71_hw/src/bx71_hw_linux.c",
    ]
    hw_inc = ["-I" + str(linux_dir / "libbx71_hw/include")]
    hw_lib = out_dir / ("bx71_hw.dll" if is_win else "libbx71_hw.so")

    def compile_c(src):
        obj = obj_dir / (src.stem + ".o")
        cmd = [cc, "-std=c11", *common_flags, "-DBX71_HW_BUILD_DLL", *hw_inc, "-c", str(src), "-o", str(obj)]
        subprocess.run(cmd, check=True, env=env)
        return obj

    with ThreadPoolExecutor(max_workers=4) as pool:
        hw_objs = list(pool.map(compile_c, hw_srcs))

    hw_link = [cc, "-shared", *[str(o) for o in hw_objs], "-o", str(hw_lib)]
    if is_win:
        hw_link += [f"-Wl,--out-implib,{out_dir / 'libbx71_hw.dll.a'}"]
    else:
        hw_link += ["-lm", "-lpthread"]
    subprocess.run(hw_link, check=True, env=env)

    # 与 CMake 共用源码清单。测试程序、命令行入口和可选 FFTW 后端不属于引擎。
    manifest = linux_dir / "daemon/sources.txt"
    daemon_srcs = [linux_dir / name for name in manifest.read_text(encoding="utf-8").splitlines() if name]
    daemon_srcs.extend([linux_dir / "daemon/src/hid_gadget.cpp", linux_dir / "daemon/src/main.cpp"])
    if args.fftw3:
        daemon_srcs.append(linux_dir / "daemon/src/fft_fftw3.cpp")
    # 当前编译缓存用文件名做键。同名源文件必须在并行编译前报错，防止目标文件互相覆盖。
    stems = [src.stem for src in hw_srcs + daemon_srcs]
    if len(set(stems)) != len(stems):
        sys.exit("Duplicate object name in host sources")

    daemon_incs = [
        "-I" + str(linux_dir / "libbx71_hw/include"),
        "-I" + str(linux_dir / "daemon/src"),
        "-I" + str(dsp_dir / "include"),
    ]
    extra_defs = ["-DBX71_USE_FFTW3"] if args.fftw3 else []

    def compile_cxx(src):
        obj = obj_dir / (src.stem + ".o")
        cmd = [cxx, "-std=c++17", *common_flags, *extra_defs, *daemon_incs, "-c", str(src), "-o", str(obj)]
        subprocess.run(cmd, check=True, env=env)
        return obj

    with ThreadPoolExecutor(max_workers=4) as pool:
        daemon_objs = list(pool.map(compile_cxx, daemon_srcs))

    daemon_exe = out_dir / ("bx71_daemon.exe" if is_win else "bx71_daemon")
    daemon_link = [cxx, *[str(o) for o in daemon_objs], "-L" + str(out_dir), "-lbx71_hw", "-o", str(daemon_exe)]
    if is_win:
        daemon_link += ["-lws2_32"]
    else:
        daemon_link += ["-Wl,-rpath,$ORIGIN", "-lm", "-lpthread"]
    if args.fftw3:
        daemon_link += ["-Wl,--wrap=_Z6fw_fftRSt6vectorISt7complexIdESaIS1_EEb", "-lfftw3"]
    subprocess.run(daemon_link, check=True, env=env)

    print("Built:", hw_lib)
    print("Built:", daemon_exe)


if __name__ == "__main__":
    main()
