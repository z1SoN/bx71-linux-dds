# BX71 · V5.2.0 数字抽取验证版

当前工程使用双通道 Q31 数据通路和板端 ARM 分析，测量协议为第 3 版。

- [FPGA 重建入口](hardware/linux_pl/build.ps1)
- [ARM 和主机共用的构建入口](linux/CMakeLists.txt)
- [测量工作台](web/server.mjs)
- [实板回归用例](linux/tests/board_cases.py)
- [上一版交付包](dist/BX71-V5.1.2-Output.zip)

在 Generator 中选择 OUT1 或 OUT2。OUT 是通道总开关，关掉后输出零码，并记住 GEN 和 TPDF 的设置。GEN 只控制波形和直流偏置。只观察抖动时请打开 OUT 和 TPDF，关闭 GEN。Link 开启时两个通道同步修改。

在 FFT 中点 Axes，再点 Peak zoom 可以放大峰顶附近的频格。20 kHz BW + zoom 还会将带宽设为 20 kHz，采样率随之降至 80 kSa/s。Bin 表示实测频格，Fit 表示估计的单音峰值。Full (Fs/2) 恢复 50 MSa/s 和 25 MHz 显示范围。低带宽的滤波与重新量化可能使单码抖动变成零。

## 采样率跟随带宽

在 Analyzer 选择带宽，再到 Generator 改频。调节 OUT1、OUT2 的频率和幅度不会修改分析时基。两个通道共用采样率。连续发生器范围为 0.1 Hz 至 25 MHz，频率字按 100 MHz 时钟换算。满速监视为 50 MSa/s，25 MHz 正好位于奈奎斯特端点，读数依赖起始相位。核对该端点用 100 MSa/s 的 live 有限记录。带宽较低时，带外激励仍能输出，但会被抗混叠滤波器衰减。

| 面板带宽 | 半带后的 CIC 倍数 C | 末级 FIR 倍数 R | 监视采样率 |
|---|---:|---:|---:|
| 20 kHz | 125 | 5 | 80 kSa/s |
| 40 kHz | 78 | 4 | 160256.4103 Sa/s |
| 100 kHz | 25 | 5 | 400 kSa/s |
| 1 MHz | 3 | 4 | 4166666.6667 Sa/s |
| 5 MHz | 旁路 | 2 | 25 MSa/s |
| 10 MHz、25 MHz、Full | 旁路 | 旁路 | 50 MSa/s |

[follow_bandwidth_locked](linux/daemon/src/engine_io.cpp#L135-L151) 由 [面板](linux/daemon/src/engine_scope.cpp#L64) 和 [Web 采集](web/dist/app.js#L479-L486) 共用。发出 `io_capture` 请求 `{"Samples":8192,"BandwidthHz":20000,"BenchSpectrum":true}`，应回读 `Decimation=625`、`SampleRateHz=80000`、`BinHz=9.765625`。协议返回整数 Hz。精确相干频率按 50000000 / D 计算，D = C × R。省略带宽的原码诊断请求沿用当前时基。保留旧协议的分频控制用于诊断和兼容，非表内抽取倍数仍使用旧路径。面板与网页同时运行时应选同一带宽，避免两个客户端交替重启采集。

## 为什么改抽取器

V5.1.2 的 100 kHz 档在 3475.36 Hz 的线性增益约为 1.0000767。满幅正弦经过补偿 FIR 后超出 Q31，32768 点中有 259 点触轨，FFT 已经无法恢复波峰。原链在最终抽取后才补偿通带，带外信号一旦折回，ARM 低通也无法分离。新链先降低 CIC 倍数，在最后一次抽取之前完成窄带滤波。

1. [监视分支](hardware/linux_pl/rtl/bx71_fabric.v#L215-L242) 在 100 MSa/s 先用 [31 抽头半带](hardware/linux_pl/rtl/bx71_halfband.v#L18-L65) 二抽一。精密档使用 Q31 系数，中心项为 1/2，半带输出仍为 Q31。数字回环满速旁路，独立有限记录和扫频保留原时基。
2. [八级 CIC](hardware/linux_pl/rtl/bx71_stream.vh#L70-L99) 以 160 位模运算累加。令 k = floor(log2(C⁸))，先右移 k − 5 位，得到带 36 个小数位的 39 位数。以 100 kHz 档为例，C = 25，k = 37，右移 32 位。剩下的 2ᵏ / C⁸ 并入 [末级系数](hardware/linux_pl/rtl/make_precision.py#L13-L42)，避免对 16 位倒数再次量化。
3. [末级 FIR](hardware/linux_pl/rtl/bx71_precision.vh#L4-L110) 缓存完整双路窗口，每个有效输出只算一次卷积。5 MHz 档用 47 抽头，其他四档用 119 抽头。12 个并行乘法通道利用对称性，每对输出需 4 或 10 拍。乘积有 68 个小数位，80 位累加后右移 37 位回到 Q31。设计幅度 0.9999995，预留约 0.00000434 dB 峰值裕量。阶跃、方波或带偏置的信号仍可能过载。
4. [计数寄存器](hardware/linux_pl/rtl/bx71_fabric.v#L307-L308) 位于 RF 基址加 0xC0、0xC4。[驱动](linux/libbx71_hw/src/bx71_hw_linux.c#L386-L396) 在 DMA 读取后采样，[io_capture](linux/daemon/src/engine_record.cpp#L146-L151) 和 [dds_capture](linux/daemon/src/engine_scope.cpp#L141-L145) 返回 `DecimatorClipsSinceStart`。它按物理 X、Y 排列，记录本监视流末级饱和累计次数，停止重启清零。计数不含前级过载，也不与最后一个 DMA 点严格对齐。比较时先核对 StreamId，再看计数增量。字段缺失表示此模式没有有效计数。

## 重建与复核

在项目根目录运行，使用 Python、NumPy 和 Vivado 2026.2。仅修改滤波指标时才需要重新生成系数。同步核对生成器打印的半带系数和 RTL 的 narrow 表，以及 [精密档路由](hardware/linux_pl/rtl/bx71_stream.vh#L170-L191) 中的 C、移位量和 [系数地址](hardware/linux_pl/rtl/precision_coeffs.vh)。不匹配时停止上板。

```powershell
python hardware/linux_pl/sim/check_precision.py
./hardware/linux_pl/sim/run_precision.ps1
./hardware/linux_pl/sim/run_fabric.ps1
./hardware/linux_pl/build.ps1 -Output build/decim-clean
```

[频响扫描](hardware/linux_pl/sim/check_precision.py) 从 RTL 解包量化系数，扫描会折回通带的各频段，不含数据舍入。[XSim 用例](hardware/linux_pl/sim/tb_precision.sv) 检查满幅正弦、通道隔离、折叠、过载计数及复位，必须同时出现 OVERLOAD_PASS 与 PRECISION_DECIM_PASS。用 [重建脚本](hardware/linux_pl/build_bx71_linux.tcl#L24-L29) 生成镜像，确认时序、总线偏斜、路由和镜像校验均通过，再配套使用 V5.2.0 ARM 库和守护进程。面板源位于同级 LVGL_Test/lvgl_vscode_project，使用 [J3 接入](linux/panel/j3.cmake)。[临时启动脚本](linux/scripts/try_board.sh) 用 start 切换，用 restore 恢复上一服务。脚本使用 FPGA Manager 加载镜像，不改 SD 启动选择。

[单音补测](linux/tests/decimator_high.c) 需要独占 DMA 并确认内部回环。旧版测试只放宽主机端频率校验，按旧 PL 版本头构建。波形采用 Q31 原码，每档保存两帧 8192 点，输入为第 71 格满幅正弦、0.8 FS 正弦、仅 TPDF 和带外激励。用 [指标脚本](linux/tests/decimator_metrics.py) 检查两帧功率平均结果，用 [对照脚本](linux/tests/decimator_report.py) 生成 HTML。实际命令为 `python linux/tests/decimator_report.py build/decim`，依赖本机的 before、after 目录、现场帧和高频原码。噪声底单位为 dBFS/bin，带宽、窗或帧长改变后不能直接比较。低带宽静音回包全零时单列为全零。

## 2026-12-05 数字回环验证

V5.1.2（PL 5.1.1）与 V5.2.0 的同机对照保存在 [离线实测报告](build/decim/BX71-AB.html) 和 [原始指标](build/decim/results.json)。这些本机证据不随源码自动分发。现场 CH1 满幅 3475.361614 Hz，100 kHz 带宽，AC、Auto LP、TPDF 开，32768 点 AP-Equiripple。4.883–100 kHz 的频格中位数从 −179.62 降至 −216.94 dBFS/bin，Q31 原码联合拟合 THD 从 −115.80 降至 −185.64 dBc，触轨 259 → 0。另测 304003.90625 Hz 单音，100 kHz 档的折叠抑制从 80.09 提升至 184.59 dB。5 MHz 档 0.8 FS 方波仍会引起末级饱和，关注计数增量，必要时降低激励。

[面板与网页控制](web/dist/app.js#L452-L485) 已移除手动采样入口。[双路编辑](web/dist/duplex.js#L41)、[发生器参数校验](linux/libbx71_hw/src/bx71_hw.c#L166-L178) 和面板上限一致。正式 USB 双路 25 MHz 通过，25 MHz + 1 Hz 被拒绝，原输出和 100 kHz 带宽已回读。25 MHz 端点另用 100 MSa/s live 记录验证，0.8 FS 输入双路读数均为 0.7999999994 FS。当前镜像为临时运行版，重启不会自动加载 V5.2.0。

## 历史归档

[切换前完整快照](archive/BX71-before-v5.zip) 包含旧工程、原手册和验证资料。[历次发布](archive/releases/) 单独保存，不参与构建或部署。
