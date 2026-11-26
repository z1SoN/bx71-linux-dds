# BX71-7020 · 嵌入式 Linux + HDMI + 可复用 FPGA IP 音频分析平台

本工程面向 **小梅哥 BX71-7020 V3（XC7Z020-2CLG400I）**，采用 **嵌入式 Linux + 独立 HDMI 触摸屏 + 可复用 FPGA PL 基元** 架构。

## 目录结构

```text
bench_test/
├── dist/bx71-7020-linux/      # 已生成的交付件（BOOT.BIN / bit / bit.bin / xsa / dtsi / 时序与资源报告）
├── docs/
│   └── PHYSICAL_GUIDE_CN.md   # DDS 1 MHz 回环 + 512B WebHID + 扫频物理原理与第一方 Ubuntu 指南
├── hardware/
│   ├── bx71_020_ps.tcl        # BX71 V3 PS7 DDR/USB/SD/UART 硬件配置
│   ├── docs/                  # BX71 V3 原理图留档
│   └── linux_pl/              # Vivado PL 源码（50 MHz DDS 回环、HDMI TMDS、bx71_pl_ctrl、XDC、Build Tcl）
├── hls/                       # sweep_product HLS 源码及已打包 Vivado IP
├── linux/                     # 自包含嵌入式 Linux 软件工程（可直接拷贝到板端编译）
│   ├── CMakeLists.txt         # 支持开启 -DBX71_USE_FFTW3=ON
│   ├── dsp/                   # 核心双精度音频 DSP 算法（与 APx500 逐点对齐）
│   ├── libbx71_hw/            # 纯 C ABI 硬件抽象层（UIO + u-dma-buf + 50 MHz DDS + 无板仿真）
│   ├── daemon/                # 常驻测量服务（USB 512B f_hid / Unix Socket / TCP / BXS1）
│   ├── dts/                   # Linux 设备树片段 bx71-linux-pl.dtsi
│   ├── scripts/               # 本机构建、USB ConfigFS f_hid 与板端启动脚本
│   └── tests/                 # 全栈自动化验证测试
└── web/                       # 免驱 WebHID 512B 上位机（DDS 1 MHz 实时示波/FFT + 连续扫频分析）
```

## 软硬件分工

- **FPGA PL v2.1.0（已时序收敛：`WNS = +0.960 ns`、`WHS = +0.033 ns`，LUT 39.06% / FF 29.98% / BRAM 57.14% / DSP 23.64%）**：
  - **50 MHz 官方 DDS 1 MHz 数字回环采集链（`S_AXI_HP0`）**：Xilinx `dds_compiler v6.0`（50 MHz 主时钟，32-bit 可编程 `PINC`，16-bit 泰勒校正正弦 + 32-bit 相位）→ `dds_wave_capture`（正弦/方波/三角波/锯齿波 + Q1.15 增益 + `sample_div` 抽取 + 回环 MUX）→ 异步 `axis_data_fifo`（50 MHz → 100 MHz）→ `axi_dma_cap` S2MM（`0x43C50000`）。
  - **HDMI 720p60 显示管线（独占 `S_AXI_HP1`）**：`AXI VDMA` + `v_tc` + `v_axi4s_vid_out` + 7 系列 `OSERDESE2` TMDS 发射器（Bank 34 `TMDS_33`），默认上电输出八色彩条用于快速硬件验证。
  - **实时流式 FFT IP（`S_AXI_HP0`）**：Xilinx `xfft v9.1`（float32、`radix_4_burst_io`、运行时可配 256–16384 点）+ `AXI DMA`，服务触摸屏实时频谱 / RTA。
  - **PL 控制与能力发现核（`0x43C40000`）**：Magic `0x42583732`、版本 `0x00020100`、能力位 `0x0F`、`dds_compiler` / `xfft` 配置桥和 HDMI 彩条切换。
  - **兼容保留** `sweep_product`（`0x43C00000`）。
- **ARM Linux PS + 512B WebHID 上位机**：
  - `libbx71_hw.so`：统一封装 UIO 与 `u-dma-buf`，支持 C++、C# (`[DllImport]`)、Python (`ctypes`) 直接调用，无板自动降级仿真。
  - `bx71_daemon`：常驻后台服务，运行双精度扫频/谐波/群延迟/Fast Sweep 算法，支持 Linux 官方 `ConfigFS f_hid`（`/dev/hidg0`，512B USB HS）、Unix Domain Socket、TCP 与 BXS1。
  - `web/`：复用 `ADS1115_TestProject` 免驱 WebHID 架构，支持 Chrome/Edge 512B USB 直连及本机 `/api/rpc` 仿真联调；物理原理详解见 [docs/PHYSICAL_GUIDE_CN.md](docs/PHYSICAL_GUIDE_CN.md)。

## 快速构建与验证

- **PC 端全栈编译与回归测试**：
  ```powershell
  python linux/scripts/build_host.py
  python linux/tests/test_linux_stack.py
  ```
- **板端 Linux 原生编译与启动**：详见 [linux/README.md](linux/README.md)。
- **重新生成 PL 比特流与 XSA（Vivado 2026.2）**：
  ```powershell
  C:\AMDDesignTools\2026.2\Vivado\bin\vivado.bat -mode batch -source hardware/linux_pl/build_bx71_linux.tcl -tclargs bit hardware/build_bx71_linux
  ```
