# BX71-7020 · DDS 1 MHz 数字回环 & 512B WebHID 物理原理与代码导读

本文档用**物理量、时钟节拍与真实数字样本**，把 BX71-7020 V3 上从 FPGA 内部 50 MHz 晶振出发、经过官方 Xilinx IP 与嵌入式 Linux 内核、最终在 Chrome/Edge 网页示波器里画出的 **1 MHz 波形与扫频曲线** 完整串联起来。

---

## 1. 全链路物理数据流

```mermaid
flowchart LR
    CLK["PS7 FCLK_CLK1<br/>50 MHz 主时钟"] --> DDS["Xilinx 官方 IP<br/>dds_compiler v6.0<br/>32-bit PINC → 16-bit Sine + Phase"]
    DDS --> CAP["dds_wave_capture.v<br/>4 波形派生 + Q1.15 增益<br/>+ sample_div 抽取 + 2×int16 打包"]
    CAP --> FIFO["Xilinx 官方 IP<br/>axis_data_fifo v2.0<br/>异步 CDC (50 MHz → 100 MHz)"]
    FIFO --> DMA["Xilinx 官方 IP<br/>axi_dma v7.1 (S2MM)<br/>突发写入 DDR3 (HP0)"]
    DMA --> CMA["Linux u-dma-buf<br/>/dev/udmabuf0 连续物理内存"]
    CMA --> DAEMON["bx71_daemon (ARM Linux)<br/>libbx71_hw + APx 扫频引擎"]
    DAEMON --> FHID["Linux 官方驱动<br/>ConfigFS f_hid (/dev/hidg0)<br/>USB 2.0 HS 512B 长报告"]
    FHID --> WEB["Chrome / Edge WebHID<br/>hid-transport.js → 触发锁相<br/>→ 示波器 & 实时 FFT / 扫频图"]
```

### 为什么这套架构全部优先复用原厂 IP 与 Linux 官方驱动？

| 层级 | 选用组件 | 来源 | 物理与工程原因 |
|---|---|---|---|
| 波形发生器 | `dds_compiler v6.0` | AMD/Xilinx 官方 IP | 内部带相位抖动抑制与泰勒级数插值，16-bit 正弦波无杂散动态范围（SFDR）高达 96 dB，远优于手写查表。 |
| 跨时钟域缓冲 | `axis_data_fifo v2.0` | AMD/Xilinx 官方 IP | 自动生成格雷码读写指针与 `XPM_CDC` 约束，安全把 50 MHz 采样流桥接到 100 MHz AXI 总线。 |
| 高速回环搬运 | `axi_dma v7.1` (S2MM) | AMD/Xilinx 官方 IP | 用 AXI-HP0 64 位突发写 DDR3，单帧 2048 点（4096 字节）搬运耗时仅约 **41 µs**（@50 MSPS），不丢一点。 |
| 实时频谱 | `xfft v9.1` | AMD/Xilinx 官方 IP | 硬件浮点 `radix_4_burst_io`，运行时可切换 256–16384 点 FFT。 |
| USB 通信协议 | Linux `ConfigFS + f_hid` | Linux 内核官方驱动 | 复用 `ADS1115_TestProject` 的免驱 WebHID 架构，但借助 Zynq USB 2.0 High-Speed 物理层，将每包长度从 64 B 提升到 **512 B**。 |
| 用户态硬件访问 | `generic-uio` + `u-dma-buf` | Linux 官方 UIO + 标准 CMA 驱动 | 无需编写不稳定内核态驱动，用户态 C 库直接 `mmap` 控制寄存器与 DMA 缓冲区，崩溃不拖垮系统。 |

---

## 2. 追踪一个真实 1 MHz 正弦波样本的物理旅程

下面我们设定目标参数：**波形 = SINE，频率 $f_{\text{out}} = 1\,\text{MHz}$，增益 = $0.80\,\text{FS}$，等效采样率 $F_s = 50\,\text{MSPS}$，单帧快照 $N = 2048$ 点**。

### 第 1 站：相位圆盘与 32 位步进值 `PINC`
- 代码位置：[bx71_hw.c](file:///c:/Users/USER/Desktop/bench_test/linux/libbx71_hw/src/bx71_hw.c) (`bx71_hw_dds_config`) 与 [bx71_pl_ctrl.v](file:///c:/Users/USER/Desktop/bench_test/hardware/linux_pl/rtl/bx71_pl_ctrl.v) (`REG_DDS_PINC = 0x20`)。
- **物理图像**：把 32 位无符号整数 `[0, 2^32 - 1]` 想象成一个一圈为 $360^\circ$（$2\pi$ 弧度）的钟表圆盘。在 $f_{\text{clk}} = 50\,\text{MHz}$ 下，时钟每滴答一次（每 20 ns），相位指针向前跨一步 `PINC`：
  $$\text{PINC} = \text{round}\!\left(\frac{f_{\text{out}}}{f_{\text{clk}}} \times 2^{32}\right) = \text{round}\!\left(\frac{10^6}{50 \times 10^6} \times 4294967296\right) = 85{,}899{,}346 = \texttt{0x051EB852}$$
- **物理精度**：
  - 最小频率分辨率 $\Delta f = 50\,\text{MHz} / 2^{32} \approx 0.01164\,\text{Hz}$。
  - 实际输出频率 $f_{\text{actual}} = 85{,}899{,}346 \times 50\,\text{MHz} / 2^{32} = 1{,}000{,}000.004\,\text{Hz}$（误差仅 0.004 Hz！）。
  - 指针每走 50 步就刚好绕圆盘整整一圈（$50 \times 20\,\text{ns} = 1\,\mu\text{s} = 1 / 1\,\text{MHz}$），因此每个正弦周期包含 **50 个样点**，波形极度光滑。

### 第 2 站：同一相位圆盘派生四种标准波形
- 代码位置：[dds_wave_capture.v](file:///c:/Users/USER/Desktop/bench_test/hardware/linux_pl/rtl/dds_wave_capture.v)。
- `dds_compiler v6.0` 每个时钟周期同时输出 16 位高精度正弦值 `dds_sine` 和 32 位当前相位 `dds_phase`。因为方波、三角波、锯齿波都是相位的确定函数，直接用同一相位派生可保证四波形严格同频同相：
  - **SINE（正弦波）**：直接取 `dds_compiler` 泰勒插值输出 `dds_sine`（`[-32767, +32767]`）。
  - **SQUARE（方波）**：看相位最高位 `phase[31]`。前半周期 `[0, π)` 最高位为 0 → 输出 `+32767`；后半周期 `[π, 2π)` 最高位为 1 → 输出 `-32767`。
  - **SAWTOOTH（锯齿波）**：直接取相位高 16 位 `phase[31:16]` 并翻转最高位（将无符号 `[0, 65535]` 平移到有符号 `[-32768, +32767]`），构成从 `-1.0 FS` 线性爬升到 `+1.0 FS` 的斜坡。
  - **TRIANGLE（三角波）**：用次高位 `phase[30]` 折叠斜坡——上升段线性递增，过峰值后镜像递减，形成严格对称的三角波（仅含奇次谐波，按 $1/n^2$ 衰减）。

### 第 3 站：Q1.15 定点增益与有符号 16 位量化
- 代码位置：[dds_wave_capture.v](file:///c:/Users/USER/Desktop/bench_test/hardware/linux_pl/rtl/dds_wave_capture.v)。
- 增益 `0.80 FS` 编码为 15 位无符号整数 `gain_q15 = round(0.80 × 32767) = 26214`。
- FPGA 用单个 DSP48 乘法器计算 `(wave_raw * gain_q15) >>> 15`，将峰值码字精确缩放到 `±26214`（对应数字满度 `±0.80 FS`，绝对不会溢出饱和削顶）。

### 第 4 站：抽取分频 `sample_div` 与高速突发快照（解决 50 MSPS vs USB 速率矛盾）
- 代码位置：[dds_wave_capture.v](file:///c:/Users/USER/Desktop/bench_test/hardware/linux_pl/rtl/dds_wave_capture.v) 与 [bx71_hw_linux.c](file:///c:/Users/USER/Desktop/bench_test/linux/libbx71_hw/src/bx71_hw_linux.c)。
- **核心物理问题**：50 MSPS × 16 bit = **100 MB/s**，超过了 USB 2.0 High-Speed 实际持续带宽（~35 MB/s），且人眼示波器每秒只需刷新 10–15 帧！
- **标准示波器解法（Capture-then-Transfer）**：
  1. ARM 端先把 `axi_dma_cap`（S2MM）配置好目标物理地址（`/dev/udmabuf0`）与长度（`2048 × 2 B = 4096 B`），做好接收准备。
  2. ARM 写 `CAP_CTRL` 触发脉冲，经双触发器跨时钟域同步到 50 MHz 域，`dds_wave_capture` 按 `sample_div` 节拍（观察 1 MHz 时 `sample_div = 1` → 50 MSPS；观察 1 kHz 时 `sample_div = 50` → 1 MSPS）精确抓取连续 2048 个样点，两两拼成 32-bit 宽字，并在最后一个 32-bit 字自动拉高 AXI-Stream `TLAST`。
  3. 仅耗时 **40.96 µs**，这帧无丢点的高速快照就静静躺在 DDR3 中；此时 Linux 再从容地把它切片通过 USB 传给浏览器。

### 第 5 站：Linux 官方 `f_hid` 512 字节长报告与 9 包拼帧
- 代码位置：[setup_usb_hid.sh](file:///c:/Users/USER/Desktop/bench_test/linux/scripts/setup_usb_hid.sh)、[hid_gadget.cpp](file:///c:/Users/USER/Desktop/bench_test/linux/daemon/src/hid_gadget.cpp)、[hid-protocol.js](file:///c:/Users/USER/Desktop/bench_test/web/dist/hid-protocol.js)。
- 沿用 `ADS1115_TestProject` 经过验证的 **显式小端二进制信封 + 无 Report ID + START/STOP/KEEPALIVE + token 隔离** 协议，但利用 Zynq High-Speed USB 将单包容量扩大 8 倍至 **512 字节**：
  - `[0]`：消息类型（`0x04 = WAVE_CHUNK`，`0x05 = SWEEP_CHUNK`，`0x03 = COMMAND`，`0x02 = ACK`）。
  - `[1]`：信封版本 `1`。
  - `[2..27]`：波形帧头（波形类型、硬件标志、`frameId`、分片号/总片数、总点数、实际采样率、32 位 `PINC`、实际频率 float32）。
  - `[28..507]`：**240 个小端 `int16` 样点**（$240 \times 2 = 480\,\text{B}$）。
  - `[508..511]`：`uint32 token`（浏览器每次连接随机生成，彻底屏蔽重连前的在途旧包）。
- **传输效率**：一帧 2048 点波形只需要 $\lceil 2048 / 240 \rceil = \mathbf{9}$ **个 512B HID 报告**，在 USB 2.0 High-Speed（125 µs 微帧）下仅需约 **1.5 ms** 即可完整送达浏览器！

### 第 6 站：浏览器触发锁相、Hann 窗 FFT 与连续扫频
- 代码位置：[app.js](file:///c:/Users/USER/Desktop/bench_test/web/dist/app.js)。
- **上升沿过零触发**：由于每次单帧快照的起采时刻与 1 MHz 相位是随机的，直接画出来波形会左右乱跳。前端在前半帧搜索首个 `samples[i-1] < 0 && samples[i] >= 0` 的过零点作为屏幕左边界，波形立刻稳定锁死。
- **实时频谱（dBFS）**：对 2048 点施加 Hann 窗（抑制非整周期截断的频谱泄漏），按相干增益 $0.5$ 与单边因子 $2$ 归一化，使得满度正弦波基波严格落在 `0.00 dBFS`，频率分辨率 $\Delta f = 50\,\text{MHz} / 2048 \approx 24.41\,\text{kHz}$；切到 1 MHz 方波时，可直接在 3 MHz、5 MHz、7 MHz 处看到清晰的奇次谐波衰减阶梯（`-9.5 dB`、`-14.0 dB`、`-16.9 dB`）。
- **连续扫频 Tab（保留 APx 双精度数学内核）**：
  - **Log Chirp（指数扫频）**：在 0.35 s 内连续扫过 100 Hz – 10 kHz，通过频域共轭逆滤波还原脉冲响应 $h(t)$，一次扫频同时得到幅频、5 种模式相频、群延迟与各次谐波失真。
  - **Fast Sweep（快速多音步进）**：离散频点稳态相干解调，适合强噪声或非线性门限系统。
  - 内置 Ch2 可控样点延时（如 12 样点 = 0.25 ms @ 48 kHz）与衰减（-6.0 dB），用于直接交叉核对幅频精度与群延迟线性相位斜率。

---

## 3. 第一方 Linux + Ubuntu 镜像构建要点

为了保证 USB `f_hid`、UIO、CMA 和 HDMI 全部开箱即用，推荐使用 **AMD/Xilinx 官方 `linux-xlnx` 内核** + **Canonical 官方 `ubuntu-base-armhf` 根文件系统**（或小梅哥官方提供的 BX71 Ubuntu SD 镜像替换以下内核配置与设备树）：

1. **内核 `menuconfig` 必选开关（全部为 Linux 主线第一方驱动）**：
   - `CONFIG_USB_GADGET=y`
   - `CONFIG_USB_CHIPIDEA=y` + `CONFIG_USB_CHIPIDEA_UDC=y`（Zynq-7000 USB0 控制器驱动）
   - `CONFIG_USB_CONFIGFS=y`
   - `CONFIG_USB_CONFIGFS_F_HID=y`（生成 `/dev/hidg0`）
   - `CONFIG_UIO=y` + `CONFIG_UIO_PDRV_GENIRQ=y`（用户态访问 `bx71_pl_ctrl` / `axi_dma_cap` / `axi_dma_fft`）
   - `CONFIG_DMA_CMA=y`（配合 bootargs `cma=64M` 提供连续 DMA 物理内存）
   - `CONFIG_FPGA=y` + `CONFIG_FPGA_MGR_ZYNQ_FPGA=y`（支持运行时通过 `/sys/class/fpga_manager/fpga0` 切换 `.bit.bin`）
2. **设备树合并**：
   - 将 [bx71-linux-pl.dtsi](file:///c:/Users/USER/Desktop/bench_test/linux/dts/bx71-linux-pl.dtsi) 合入板级 DTS，并在板级 DTS 中将 USB0 设为从机或 OTG 模式：
     ```dts
     &usb0 {
         dr_mode = "peripheral";
     };
     ```
   - `bootargs` 增加：`uio_pdrv_genirq.of_id=generic-uio cma=64M`
3. **板端一键启动（Ubuntu / Debian ARMv7）**：
   ```bash
   # 1. 板端原生编译（约 30 秒）
   cmake -S linux -B linux/build -DCMAKE_BUILD_TYPE=Release
   cmake --build linux/build -j2

   # 2. 注册 512B USB Custom HID 并启动常驻测量服务
   sudo BX71_DAEMON=$PWD/linux/build/bx71_daemon \
        BX71_LIB_DIR=$PWD/linux/build \
        ./linux/scripts/setup_board.sh \
          --bit /lib/firmware/bx71_linux.bit.bin \
          --hidg /dev/hidg0
   ```
4. **PC 端打开网页上位机（无需安装任何驱动）**：
   ```powershell
   node web/server.mjs
   # 浏览器访问 http://127.0.0.1:8765
   # 实板：点击「连接 USB (WebHID 512B)」
   # 无板仿真：另开终端运行 build\linux-stack-host\bx71_daemon.exe --mode sim --tcp 17171，再点「连接本机引擎」
   ```
