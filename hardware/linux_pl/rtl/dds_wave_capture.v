`timescale 1ns / 1ps

// =============================================================================
// dds_wave_capture.v
//
// 物理功能说明：
//   本模块本身不重新发明 DDS，而是直接复用 Xilinx 官方 DDS Compiler v6.0
//   在 50 MHz 精密采样时钟下产生的：
//     - 16 位高精度正弦样点 dds_sine (SFDR > 90 dB)
//     - 32 位相位累加器输出 dds_phase (0..2^32-1 对应圆周 0..2*pi 弧度)
//
//   在此基础上完成三件极简物理变换：
//     1) 4 种波形选择（同源相位，零相位漂移）：
//          0 = Sine     : 直接取官方 DDS 正弦波
//          1 = Square   : 取相位最高位 phase[31]，前 180° 输出 +满幅、后 180° 输出 -满幅
//          2 = Triangle : 前 180° 随相位线性爬升，后 180° 按位取反线性下降
//          3 = Sawtooth : 取相位高 16 位加偏置，从 -满幅 线性爬升到 +满幅 后回折
//     2) Q1.15 数字幅度控制（gain_q15 = 32767 代表 1.0 FS 满量程）
//     3) 可编程采样抽取（sample_div = 1 时为 50 MSPS，每拍 20 ns；
//        例如 1 MHz 正弦波每周期采 50 点，1 MHz 方波可无混叠保留至 23 次谐波）
//        + 数字回环 MUX（loopback_sel=0 选内部 DDS；=1 预留外部真实 ADC）
//        + 示波器快照帧打包器（数够 cap_len 个有效样点自动拉高 TLAST 结束 AXI DMA）。
// =============================================================================
module dds_wave_capture (
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 clk_50m CLK" *)
    (* X_INTERFACE_PARAMETER = "ASSOCIATED_BUSIF s_axis_dds_data:s_axis_dds_phase:m_axis_cap, ASSOCIATED_RESET rst_50m_n" *)
    input  wire        clk_50m,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 rst_50m_n RST" *)
    (* X_INTERFACE_PARAMETER = "POLARITY ACTIVE_LOW" *)
    input  wire        rst_50m_n,

    // 来自 Xilinx 官方 DDS Compiler v6.0 的正弦波与相位输出
    input  wire [15:0] s_axis_dds_data_tdata,
    input  wire        s_axis_dds_data_tvalid,
    input  wire [31:0] s_axis_dds_phase_tdata,
    input  wire        s_axis_dds_phase_tvalid,

    // 预留外部 ADC 通道（loopback_sel = 1 时生效；本次数字回环实验置 0）
    input  wire [15:0] ext_adc_data,
    input  wire        ext_adc_valid,

    // 来自 bx71_pl_ctrl (100 MHz AXI 域) 的静态/准静态控制参数
    input  wire [1:0]  wave_type,     // 0=Sine, 1=Square, 2=Triangle, 3=Sawtooth
    input  wire        dds_enable,
    input  wire        loopback_sel,  // 0=内部数字回环, 1=外部 ADC
    input  wire [15:0] gain_q15,      // 无符号 Q1.15 幅度 (0..32767 -> 0..1.0 FS)
    input  wire [31:0] sample_div,    // 采样率分频比 (>=1; Fs = 50MHz / sample_div)
    input  wire [15:0] cap_len,       // 每帧快照抓取点数 (如 1024 / 2048 / 4096)
    input  wire        cap_start_tog, // 翻转触发一次新的快照抓帧（安全跨时钟域）

    // 输出到 Xilinx 官方 AXI4-Stream Data FIFO (再进 AXI DMA S2MM -> DDR)
    // 使用 32-bit 打包（每拍打包 2 个 int16 样点：[15:0]=偶样点, [31:16]=奇样点）
    // 物理好处：相同 50 MHz 节拍下 FIFO/DMA 吞吐翻倍，天然满足 32-bit AXI DMA 对齐
    output reg  [31:0] m_axis_cap_tdata,
    output reg         m_axis_cap_tvalid,
    output reg         m_axis_cap_tlast,
    input  wire        m_axis_cap_tready,

    // 实时输出 16-bit 波形（后续接真实 DAC 时直接连出）
    output reg  [15:0] dac_wave_out,
    output reg         cap_busy,
    output reg         cap_done_tog
);
    // 1. 将 100 MHz 域的翻转触发信号同步到 50 MHz 采样域
    (* ASYNC_REG = "TRUE" *) reg [2:0] start_sync;
    always @(posedge clk_50m) begin
        if (!rst_50m_n) start_sync <= 3'b000;
        else            start_sync <= {start_sync[1:0], cap_start_tog};
    end
    wire start_pulse = start_sync[2] ^ start_sync[1];

    // 2. 从官方 DDS 的 32 位相位派生 4 种满量程 16 位有符号波形
    wire signed [15:0] sin_s16 = s_axis_dds_data_tdata;
    // 方波：phase[31]==0 为前半周 (+32767)，==1 为后半周 (-32767)
    wire signed [15:0] sqr_s16 = s_axis_dds_phase_tdata[31] ? -16'sd32767 : 16'sd32767;
    // 锯齿波：phase[31:16] 从 0x0000 线性增至 0xFFFF，最高位取反即得有符号 [-32768, +32767]
    wire signed [15:0] saw_s16 = {~s_axis_dds_phase_tdata[31], s_axis_dds_phase_tdata[30:16]};
    // 三角波：phase[31]==0 时取 phase[30:15] 线性上升；==1 时取 ~phase[30:15] 线性下降
    wire [15:0] tri_u16 = s_axis_dds_phase_tdata[31]
                        ? ~s_axis_dds_phase_tdata[30:15]
                        :  s_axis_dds_phase_tdata[30:15];
    wire signed [15:0] tri_s16 = {~tri_u16[15], tri_u16[14:0]};

    reg signed [15:0] raw_wave;
    always @(*) begin
        case (wave_type)
            2'd0:    raw_wave = sin_s16;
            2'd1:    raw_wave = sqr_s16;
            2'd2:    raw_wave = tri_s16;
            default: raw_wave = saw_s16;
        endcase
    end

    // 3. Q1.15 幅度乘法流水（单拍寄存，确保 50 MHz 宽松时序）
    //    物理意义：scaled = raw_wave * (gain_q15 / 32768)
    reg signed [15:0] scaled_wave;
    reg               scaled_valid;
    wire signed [32:0] mult_full = raw_wave * $signed({1'b0, gain_q15});

    always @(posedge clk_50m) begin
        if (!rst_50m_n) begin
            scaled_wave  <= 16'sd0;
            scaled_valid <= 1'b0;
            dac_wave_out <= 16'd0;
        end else begin
            scaled_valid <= s_axis_dds_data_tvalid && s_axis_dds_phase_tvalid;
            if (dds_enable)
                scaled_wave <= mult_full[30:15];
            else
                scaled_wave <= 16'sd0;
            dac_wave_out <= scaled_wave;
        end
    end

    // 4. 数字回环 MUX：0 = 内部 DDS 数字回环，1 = 未来外部 ADC
    wire [15:0] mux_sample = loopback_sel ? ext_adc_data  : scaled_wave;
    wire        mux_valid  = loopback_sel ? ext_adc_valid : scaled_valid;

    // 5. 可编程采样抽取分频器（Fs_eff = 50 MHz / sample_div）
    reg [31:0] div_cnt;
    wire [31:0] div_limit = (sample_div <= 32'd1) ? 32'd0 : (sample_div - 32'd1);
    reg        decim_tick;

    always @(posedge clk_50m) begin
        if (!rst_50m_n || start_pulse) begin
            div_cnt    <= 32'd0;
            decim_tick <= 1'b0;
        end else if (mux_valid) begin
            if (div_cnt >= div_limit) begin
                div_cnt    <= 32'd0;
                decim_tick <= 1'b1;
            end else begin
                div_cnt    <= div_cnt + 32'd1;
                decim_tick <= 1'b0;
            end
        end else begin
            decim_tick <= 1'b0;
        end
    end

    // 6. 示波器快照帧抓取器：将每 2 个 int16 样点打包成 1 个 32-bit AXI-Stream word
    //    在最后一个 word 自动拉高 TLAST，通知 Xilinx AXI DMA S2MM 结束本帧搬运。
    reg [15:0] sample_lo;
    reg        have_lo;
    reg [15:0] words_left; // cap_len / 2

    always @(posedge clk_50m) begin
        if (!rst_50m_n) begin
            cap_busy          <= 1'b0;
            cap_done_tog      <= 1'b0;
            have_lo           <= 1'b0;
            sample_lo         <= 16'd0;
            words_left        <= 16'd0;
            m_axis_cap_tdata  <= 32'd0;
            m_axis_cap_tvalid <= 1'b0;
            m_axis_cap_tlast  <= 1'b0;
        end else begin
            if (m_axis_cap_tvalid && m_axis_cap_tready) begin
                m_axis_cap_tvalid <= 1'b0;
                m_axis_cap_tlast  <= 1'b0;
            end

            if (start_pulse && !cap_busy) begin
                cap_busy   <= 1'b1;
                have_lo    <= 1'b0;
                // 至少抓取 2 个样点 (1 word)，向上保证偶数长度
                words_left <= (cap_len < 16'd2) ? 16'd1 : cap_len[15:1];
            end else if (cap_busy && decim_tick) begin
                if (!have_lo) begin
                    sample_lo <= mux_sample;
                    have_lo   <= 1'b1;
                end else begin
                    have_lo <= 1'b0;
                    // 若下游 FIFO 可接收（正常情况下 FIFO 深度 1024+ 永不反压）
                    m_axis_cap_tdata  <= {mux_sample, sample_lo};
                    m_axis_cap_tvalid <= 1'b1;
                    if (words_left <= 16'd1) begin
                        m_axis_cap_tlast <= 1'b1;
                        cap_busy         <= 1'b0;
                        cap_done_tog     <= ~cap_done_tog;
                        words_left       <= 16'd0;
                    end else begin
                        m_axis_cap_tlast <= 1'b0;
                        words_left       <= words_left - 16'd1;
                    end
                end
            end
        end
    end
endmodule
