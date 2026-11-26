# BX71-7020 嵌入式 Linux + HDMI + 可复用 FPGA IP 架构底座

本目录是 **100% 自包含** 的嵌入式 Linux 软件工程，内置经过 APx500 逐点对齐验证的 C++17 音频 DSP 算法（`dsp/`），可直接整目录拷贝到 Zynq Linux 板端编译运行：

1. **FPGA PL 可复用硬件基元**（[hardware/linux_pl/](../hardware/linux_pl/)）：
   - **HDMI 720p60 显示管线**（`AXI VDMA` + `v_tc` + `v_axi4s_vid_out` + 自包含 7 系列 `OSERDESE2` TMDS 编码器 `rgb2dvi_tx`，引脚按 BX71 V3 原理图第 5/6/10 页 Bank 34 `TMDS_33` 约束），独占 **`S_AXI_HP1`**，与 DSP 内存带宽隔离；内置硬件彩条测试模式，未启 Linux DRM 前即可验证 HDMI 接线。
   - **实时流式 FFT 加速器**（Xilinx `xfft v9.1` float32，运行时可配 256–16384 点 + `AXI DMA`），挂载 **`S_AXI_HP0`**，用于独立触摸屏 30–60 fps 实时 RTA / 频谱显示。
   - **PL 控制与能力发现核**（`bx71_pl_ctrl` @ `0x43C40000`）：提供硬件 Magic（`0x42583732`）、版本号、IP 能力位掩码、`xfft` 配置桥和 HDMI 彩条开关。
   - **保留向后兼容**的 `sweep_product`（`0x43C00000`）。

2. **纯 C ABI 硬件抽象库 `libbx71_hw`**（[linux/libbx71_hw/](libbx71_hw/)）：
   - Zynq Linux 端通过 **UIO + `u-dma-buf`** 自动发现设备并驱动 PL IP（支持带 Cache 映射与显式同步）；
   - PC/无板环境自动降级为软件仿真后端（`BX71_HW_MODE_SIM`），上层 UI 与算法零改动即可脱板开发；
   - 纯 C 导出接口（[bx71_hw.h](libbx71_hw/include/bx71_hw.h)），C++ 直接链接、C# 可 `[DllImport("libbx71_hw.so")]`、Python 可 `ctypes` 调用。

3. **Linux C++ 常驻测量服务 `bx71_daemon`**（[linux/daemon/](daemon/)）：
   - 内置 `dsp/` 扫频算法，支持编译期开启 `-DBX71_USE_FFTW3=ON` 链接 **FFTW3** 加速大点数双精度 FFT；
   - 新增面向本地屏幕与版本演进的命令：`capabilities`、`status`、`rta_fft`、`hdmi_control`，同时 100% 兼容原有 `prepare / window / open-loop / measure / present`；
   - 支持 **Unix Domain Socket**（`--unix /run/bx71/engine.sock`，供本地 HDMI UI 极速通信）、**本机 TCP**（`--tcp 17171`，方便跨机/Web 调试）和 **旧版 BXS1 `--stdio`**。

---

## 地址与中断映射表

| 外设 / IP | AXI-Lite 基址 | DDR HP 端口 | Linux 驱动 / UIO 名 | IRQ_F2P (GIC SPI) |
| :--- | :--- | :--- | :--- | :--- |
| `sweep_product` | `0x43C00000` | `HP0` | `generic-uio` (`sweep_product`) | — |
| `axi_dma_fft` (`xfft`) | `0x43C10000` | `HP0` | `generic-uio` (`axi_dma_fft`) | 29 (MM2S), 30 (S2MM) |
| `axi_vdma_hdmi` | `0x43C20000` | `HP1` | `xilinx-vdma` (DRM) | 31 (MM2S) |
| `v_tc_hdmi` | `0x43C30000` | — | `xlnx,v-tc-6.1` (DRM) | 32 |
| `bx71_pl_ctrl` | `0x43C40000` | — | `generic-uio` (`bx71_pl_ctrl`) | — |

设备树片段见 [bx71-linux-pl.dtsi](dts/bx71-linux-pl.dtsi)。

---

## 构建与验证

### 1. 本机快速构建与全栈验证（Windows MinGW / Linux GCC）

```powershell
python linux/scripts/build_host.py
python linux/tests/test_linux_stack.py
```

### 2. Zynq Linux 板上原生编译或交叉编译（CMake，推荐开启 FFTW3）

```bash
# 在 BX71 Linux（如 Debian/Ubuntu ARMv7）上安装依赖后编译：
sudo apt-get install -y build-essential cmake libfftw3-dev
cmake -S linux -B build-arm -DBX71_USE_FFTW3=ON -DCMAKE_INSTALL_PREFIX=/opt/bx71
cmake --build build-arm -j2
sudo cmake --install build-arm
```

### 3. 生成新的 FPGA Bitstream & XSA（Vivado 2026.2）

```powershell
# 先快速校验 Block Design：
C:\AMDDesignTools\2026.2\Vivado\bin\vivado.bat -mode batch -source hardware/linux_pl/build_bx71_linux.tcl -tclargs bd hardware/build_bx71_linux

# 完整综合、实现并导出 bx71_linux.bit 和 bx71_linux.xsa：
C:\AMDDesignTools\2026.2\Vivado\bin\vivado.bat -mode batch -source hardware/linux_pl/build_bx71_linux.tcl -tclargs bit hardware/build_bx71_linux
```

### 4. 板上启动与 HDMI 彩条自检

1. 将 [bx71-linux-pl.dtsi](dts/bx71-linux-pl.dtsi) 合入你的 Linux 设备树并确认内核启动参数包含 `uio_pdrv_genirq.of_id=generic-uio cma=64M`。
2. 加载新 bitstream 后，**HDMI 接口默认会直接输出 1280×720@60Hz 硬件彩条**，无需等桌面启动即可确认硬件链路正常。
3. 运行启动脚本（加 `--live-hdmi` 切换为 Linux DRM 帧缓冲输出）：

```bash
sudo ./linux/scripts/setup_board.sh --sock /run/bx71/engine.sock --live-hdmi
```

---

## 上层本地协议与 C# 调用示例

- **Unix Socket / TCP 本地协议**：`[4 字节小端长度] + "<操作名>\n<UTF-8 JSON>"`，服务端返回同样 4 字节长度前缀的 JSON（出错返回 `!BX71ERROR\n<原因>`）。
- **C# 直接调用 `libbx71_hw.so`（无需 Python/管道）**：

```csharp
[DllImport("bx71_hw", CallingConvention = CallingConvention.Cdecl)]
static extern IntPtr bx71_hw_open(int mode); // 0=AUTO, 1=HW, 2=SIM

[DllImport("bx71_hw", CallingConvention = CallingConvention.Cdecl)]
static extern int bx71_hw_rta_spectrum_f32(IntPtr hw, float[] samples, float[] magDbfs, uint n);
```
