# BX71 LogChirp 频域乘积核

`sweep_product` 接收 BX71 ARM 端准备好的 FFT 复数频点 `Y` 与分母倒数 `inv`，计算 `H = Y × inv`。`inv` 的实虚部、符号及保护分支由调用方按原算法准备。

## DDR 接口

数据为小端 binary64。输入、输出需要使用独立且互不重叠的 DDR 缓冲区，输入基址按 32 字节对齐，输出基址按 16 字节对齐。统一按 64 字节对齐即可。每次执行处理 1 到 32768 行，超出时由调用者分块。行数为 0 或大于 32768 时，内核完成但不读写 DDR。

| 缓冲区 | 行跨度 | 行内偏移与字段 |
| --- | ---: | --- |
| 输入 | 32 字节 | 0 `Yre`、8 `Yim`、16 `invRe`、24 `invIm` |
| 输出 | 16 字节 | 0 `Hre`、8 `Him` |

AXI4 主端口为 `m_axi_ddr`，数据宽度 256 位、地址宽度 64 位。通过 AXI 互连接入 Zynq PS 的 64 位 HP 端口。AXI4-Lite 从端口为 `s_axi_control`，控制数据宽度 32 位。寄存器地址以生成的 `xsweep_product_hw.h` 为准。

| AXI4-Lite 偏移 | 用途 |
| --- | --- |
| `0x00` | 位 0 启动、位 1 完成并在读取后清除、位 2 空闲 |
| `0x10`、`0x14` | 输入 DDR 物理地址低、高 32 位 |
| `0x1c`、`0x20` | 输出 DDR 物理地址低、高 32 位 |
| `0x28` | 处理行数 |

PS 使用可缓存内存时，应在启动前写回输入和输出缓冲区对应的缓存范围，在确认完成后使输出缓存失效。

## 构建和验证

在设置好 AMD Vitis 2026.2 环境的终端中，从本目录执行下列命令。Windows 可使用 `vitis-run.bat` 和 `v++.bat`。

```text
vitis-run --mode hls --config hls_config.cfg --work_dir sweep_product --csim
v++ --compile --mode hls --config hls_config.cfg --work_dir sweep_product
vitis-run --mode hls --config hls_config.cfg --work_dir sweep_product --cosim
```

- Vivado IP 仓库位于 `sweep_product/hls/impl/ip`，VLNV 为 `xilinx.com:hls:sweep_product:1.0`。
- Vitis HLS 2026.2 的 C 仿真和 XSim Verilog 协同仿真均通过。六个事务使用同一组输入和独立的 `std::complex<double>` 参考，覆盖符号、抵消、32768 行满块、短块和无效行数。测试使用位比较检查两路结果和短块后的输出哨兵。原始报告位于 `sweep_product/hls/csim/report/sweep_product_csim.log` 和 `sweep_product/hls/sim/report/sweep_product_cosim.rpt`。
- 100 MHz HLS 综合目标下，报告估计时钟周期为 7.3 ns，循环 II 为 2。该估计使用 HLS 模型，整条 DDR 路径的延迟、吞吐和时序以系统实现与实测为准。
- 验证数据覆盖普通有限浮点值和零。硬件使用 AMD Floating-Point Operator v7.2，其乘法及加减法会将次正规数按有符号零处理。[AMD PG060](https://docs.amd.com/r/en-US/pg060-floating-point/Denormalized-Numbers)
