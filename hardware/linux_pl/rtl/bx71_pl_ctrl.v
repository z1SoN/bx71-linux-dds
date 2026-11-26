`timescale 1ns / 1ps

// =============================================================================
// bx71_pl_ctrl.v
//
// 轻量级 AXI4-Lite 控制与能力发现寄存器核（100 MHz AXI 域）
// 物理职责：作为 ARM Linux 与 FPGA 各官方 IP 之间的统一“控制面板”，
//           避免为每个小参数单独例化一堆 GPIO，同时提供硬件版本自检。
//
// 寄存器地址表（字节偏移，基址 0x43C4_0000）：
//   0x00 (RO): MAGIC          = 0x42583732 ("BX72")，软件启动先读此值验证 PL 已正确加载
//   0x04 (RO): VERSION        = 0x00020100 (v2.1.0)
//   0x08 (RO): CAPABILITIES   = bit0: sweep_product, bit1: xfft_f32_16k,
//                               bit2: hdmi_vdma,     bit3: dds_1mhz_loopback
//   0x0C (RW): FFT_CFG_DATA   = [4:0] NFFT (log2(N), 8..14), [8] FWD_INV (1=FFT, 0=IFFT)
//   0x10 (RW): FFT_CFG_CTRL   = 写 bit0=1 触发一拍 xfft 配置握手；读 bit0=pending, bit1=done
//   0x14 (RW): HDMI_CTRL      = bit0: test_pat_en (默认 1 显示 720p60 彩条，清 0 切 Linux DRM)
//   0x18 (RO): STATUS         = bit0: hdmi_locked, bit1: xfft_cfg_tready,
//                               bit2: dds_cfg_tready, bit3: cap_busy
//   0x20 (RW): DDS_PINC       = 32 位 DDS 相位步进字 (Fs=50MHz 时 PINC = round(f/50e6 * 2^32))
//                               写入该寄存器会自动向官方 DDS Compiler 发送配置握手！
//   0x24 (RW): DDS_CTRL       = [1:0] wave_type (0=Sine,1=Square,2=Triangle,3=Sawtooth),
//                               [2]   dds_enable,
//                               [3]   loopback_sel (0=内部数字回环, 1=外部ADC),
//                               [19:4] gain_q15 (0..32767 -> 0..1.0 FS)
//   0x28 (RW): DDS_SAMPLE_DIV = 32 位采样率抽取比 (>=1; 1=50 MSPS, 50=1 MSPS, 1042≈48 kSPS)
//   0x2C (RW): CAP_LEN        = [15:0] 单帧快照抓取样点数 (偶数, 如 1024 / 2048 / 4096)
//   0x30 (RW): CAP_CTRL       = 写 bit0=1 触发一次快照抓帧；读 bit0=busy, bit1=done(粘滞)
// =============================================================================
module bx71_pl_ctrl #(
    parameter [31:0] PL_VERSION      = 32'h0002_0100,
    parameter [31:0] PL_CAPABILITIES = 32'h0000_000F
) (
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 s_axi_aclk CLK" *)
    (* X_INTERFACE_PARAMETER = "ASSOCIATED_BUSIF s_axi:m_axis_fft_cfg:m_axis_dds_cfg, ASSOCIATED_RESET s_axi_aresetn" *)
    input  wire        s_axi_aclk,
    (* X_INTERFACE_INFO = "xilinx.com:signal:reset:1.0 s_axi_aresetn RST" *)
    (* X_INTERFACE_PARAMETER = "POLARITY ACTIVE_LOW" *)
    input  wire        s_axi_aresetn,

    // AXI4-Lite 从接口
    input  wire [5:0]  s_axi_awaddr,
    input  wire        s_axi_awvalid,
    output reg         s_axi_awready,
    input  wire [31:0] s_axi_wdata,
    input  wire [3:0]  s_axi_wstrb,
    input  wire        s_axi_wvalid,
    output reg         s_axi_wready,
    output reg  [1:0]  s_axi_bresp,
    output reg         s_axi_bvalid,
    input  wire        s_axi_bready,

    input  wire [5:0]  s_axi_araddr,
    input  wire        s_axi_arvalid,
    output reg         s_axi_arready,
    output reg  [31:0] s_axi_rdata,
    output reg  [1:0]  s_axi_rresp,
    output reg         s_axi_rvalid,
    input  wire        s_axi_rready,

    // AXI4-Stream 配置口 -> Xilinx 官方 xfft IP (16-bit)
    output wire [15:0] m_axis_fft_cfg_tdata,
    output reg         m_axis_fft_cfg_tvalid,
    input  wire        m_axis_fft_cfg_tready,

    // AXI4-Stream 配置口 -> Xilinx 官方 DDS Compiler IP (32-bit PINC，经 AXIS FIFO 跨至 50MHz)
    output wire [31:0] m_axis_dds_cfg_tdata,
    output reg         m_axis_dds_cfg_tvalid,
    input  wire        m_axis_dds_cfg_tready,

    // HDMI 彩条控制与跨时钟域锁定状态
    output reg         hdmi_test_pat_en,
    input  wire        hdmi_vid_locked,

    // DDS 波形与回环捕获控制输出（驱动 50 MHz 域 dds_wave_capture）
    output reg  [1:0]  dds_wave_type,
    output reg         dds_enable,
    output reg         dds_loopback_sel,
    output reg  [15:0] dds_gain_q15,
    output reg  [31:0] dds_sample_div,
    output reg  [15:0] cap_len,
    output reg         cap_start_tog,
    input  wire        cap_busy_50m,
    input  wire        cap_done_tog_50m
);
    localparam [31:0] PL_MAGIC = 32'h4258_3732; // "BX72"

    reg [15:0] fft_cfg_reg;
    reg        fft_cfg_done;
    reg [31:0] dds_pinc_reg;
    reg        cap_done_latched;
    reg [5:0]  awaddr_lat;
    reg        aw_en;

    // 跨时钟域两级同步器（避免亚稳态，并配合 XDC false_path 收敛时序）
    (* ASYNC_REG = "TRUE" *) reg [1:0] hdmi_locked_sync;
    (* ASYNC_REG = "TRUE" *) reg [1:0] cap_busy_sync;
    (* ASYNC_REG = "TRUE" *) reg [2:0] cap_done_sync;

    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            hdmi_locked_sync <= 2'b00;
            cap_busy_sync    <= 2'b00;
            cap_done_sync    <= 3'b000;
        end else begin
            hdmi_locked_sync <= {hdmi_locked_sync[0], hdmi_vid_locked};
            cap_busy_sync    <= {cap_busy_sync[0], cap_busy_50m};
            cap_done_sync    <= {cap_done_sync[1:0], cap_done_tog_50m};
        end
    end

    wire cap_done_pulse = cap_done_sync[2] ^ cap_done_sync[1];

    assign m_axis_fft_cfg_tdata = fft_cfg_reg;
    assign m_axis_dds_cfg_tdata = dds_pinc_reg;

    // AXI-Lite 写通道握手
    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            s_axi_awready <= 1'b0;
            s_axi_wready  <= 1'b0;
            s_axi_bvalid  <= 1'b0;
            s_axi_bresp   <= 2'b00;
            awaddr_lat    <= 6'd0;
            aw_en         <= 1'b1;
        end else begin
            if (!s_axi_awready && s_axi_awvalid && s_axi_wvalid && aw_en) begin
                s_axi_awready <= 1'b1;
                s_axi_wready  <= 1'b1;
                awaddr_lat    <= s_axi_awaddr;
                aw_en         <= 1'b0;
            end else begin
                s_axi_awready <= 1'b0;
                s_axi_wready  <= 1'b0;
                if (s_axi_bvalid && s_axi_bready)
                    aw_en <= 1'b1;
            end

            if (s_axi_awready && s_axi_awvalid && s_axi_wready && s_axi_wvalid && !s_axi_bvalid) begin
                s_axi_bvalid <= 1'b1;
                s_axi_bresp  <= 2'b00;
            end else if (s_axi_bvalid && s_axi_bready) begin
                s_axi_bvalid <= 1'b0;
            end
        end
    end

    wire wr_en = s_axi_awready && s_axi_awvalid && s_axi_wready && s_axi_wvalid;

    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            fft_cfg_reg           <= 16'h010A;        // 默认 NFFT=10 (1024), FWD=1
            m_axis_fft_cfg_tvalid <= 1'b0;
            fft_cfg_done          <= 1'b0;
            hdmi_test_pat_en      <= 1'b1;            // 上电默认输出 720p60 彩条
            dds_pinc_reg          <= 32'd8589935;     // 默认 100 kHz @ 50 MHz
            m_axis_dds_cfg_tvalid <= 1'b0;
            dds_wave_type         <= 2'd0;            // 默认正弦波
            dds_enable            <= 1'b1;
            dds_loopback_sel      <= 1'b0;            // 默认内部数字回环
            dds_gain_q15          <= 16'd26214;       // 默认 0.8 FS
            dds_sample_div        <= 32'd1;           // 默认 50 MSPS
            cap_len               <= 16'd2048;        // 默认抓 2048 点
            cap_start_tog         <= 1'b0;
            cap_done_latched      <= 1'b0;
        end else begin
            if (m_axis_fft_cfg_tvalid && m_axis_fft_cfg_tready) begin
                m_axis_fft_cfg_tvalid <= 1'b0;
                fft_cfg_done          <= 1'b1;
            end
            if (m_axis_dds_cfg_tvalid && m_axis_dds_cfg_tready) begin
                m_axis_dds_cfg_tvalid <= 1'b0;
            end
            if (cap_done_pulse) begin
                cap_done_latched <= 1'b1;
            end

            if (wr_en) begin
                case (awaddr_lat[5:2])
                    4'h3: begin // 0x0C: FFT_CFG_DATA
                        if (s_axi_wstrb[0]) fft_cfg_reg[7:0]  <= s_axi_wdata[7:0];
                        if (s_axi_wstrb[1]) fft_cfg_reg[15:8] <= s_axi_wdata[15:8];
                    end
                    4'h4: begin // 0x10: FFT_CFG_CTRL
                        if (s_axi_wstrb[0] && s_axi_wdata[0]) begin
                            m_axis_fft_cfg_tvalid <= 1'b1;
                            fft_cfg_done          <= 1'b0;
                        end
                    end
                    4'h5: begin // 0x14: HDMI_CTRL
                        if (s_axi_wstrb[0]) hdmi_test_pat_en <= s_axi_wdata[0];
                    end
                    4'h8: begin // 0x20: DDS_PINC (写入即触发官方 DDS 更新频率字)
                        if (s_axi_wstrb[0]) dds_pinc_reg[7:0]   <= s_axi_wdata[7:0];
                        if (s_axi_wstrb[1]) dds_pinc_reg[15:8]  <= s_axi_wdata[15:8];
                        if (s_axi_wstrb[2]) dds_pinc_reg[23:16] <= s_axi_wdata[23:16];
                        if (s_axi_wstrb[3]) dds_pinc_reg[31:24] <= s_axi_wdata[31:24];
                        m_axis_dds_cfg_tvalid <= 1'b1;
                    end
                    4'h9: begin // 0x24: DDS_CTRL
                        if (s_axi_wstrb[0]) begin
                            dds_wave_type    <= s_axi_wdata[1:0];
                            dds_enable       <= s_axi_wdata[2];
                            dds_loopback_sel <= s_axi_wdata[3];
                            dds_gain_q15[3:0] <= s_axi_wdata[7:4];
                        end
                        if (s_axi_wstrb[1]) dds_gain_q15[11:4]  <= s_axi_wdata[15:8];
                        if (s_axi_wstrb[2]) dds_gain_q15[15:12] <= s_axi_wdata[19:16];
                    end
                    4'hA: begin // 0x28: DDS_SAMPLE_DIV
                        if (s_axi_wstrb[0]) dds_sample_div[7:0]   <= s_axi_wdata[7:0];
                        if (s_axi_wstrb[1]) dds_sample_div[15:8]  <= s_axi_wdata[15:8];
                        if (s_axi_wstrb[2]) dds_sample_div[23:16] <= s_axi_wdata[23:16];
                        if (s_axi_wstrb[3]) dds_sample_div[31:24] <= s_axi_wdata[31:24];
                    end
                    4'hB: begin // 0x2C: CAP_LEN
                        if (s_axi_wstrb[0]) cap_len[7:0]  <= s_axi_wdata[7:0];
                        if (s_axi_wstrb[1]) cap_len[15:8] <= s_axi_wdata[15:8];
                    end
                    4'hC: begin // 0x30: CAP_CTRL
                        if (s_axi_wstrb[0] && s_axi_wdata[0]) begin
                            cap_start_tog    <= ~cap_start_tog;
                            cap_done_latched <= 1'b0;
                        end
                    end
                    default: ;
                endcase
            end
        end
    end

    // AXI-Lite 读通道
    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            s_axi_arready <= 1'b0;
            s_axi_rvalid  <= 1'b0;
            s_axi_rresp   <= 2'b00;
            s_axi_rdata   <= 32'd0;
        end else begin
            if (!s_axi_arready && s_axi_arvalid && !s_axi_rvalid) begin
                s_axi_arready <= 1'b1;
                s_axi_rvalid  <= 1'b1;
                s_axi_rresp   <= 2'b00;
                case (s_axi_araddr[5:2])
                    4'h0:    s_axi_rdata <= PL_MAGIC;
                    4'h1:    s_axi_rdata <= PL_VERSION;
                    4'h2:    s_axi_rdata <= PL_CAPABILITIES;
                    4'h3:    s_axi_rdata <= {16'd0, fft_cfg_reg};
                    4'h4:    s_axi_rdata <= {30'd0, fft_cfg_done, m_axis_fft_cfg_tvalid};
                    4'h5:    s_axi_rdata <= {31'd0, hdmi_test_pat_en};
                    4'h6:    s_axi_rdata <= {28'd0, cap_busy_sync[1], m_axis_dds_cfg_tready,
                                             m_axis_fft_cfg_tready, hdmi_locked_sync[1]};
                    4'h8:    s_axi_rdata <= dds_pinc_reg;
                    4'h9:    s_axi_rdata <= {12'd0, dds_gain_q15, dds_loopback_sel, dds_enable, dds_wave_type};
                    4'hA:    s_axi_rdata <= dds_sample_div;
                    4'hB:    s_axi_rdata <= {16'd0, cap_len};
                    4'hC:    s_axi_rdata <= {29'd0, m_axis_dds_cfg_tvalid, cap_done_latched, cap_busy_sync[1]};
                    default: s_axi_rdata <= 32'd0;
                endcase
            end else begin
                s_axi_arready <= 1'b0;
                if (s_axi_rvalid && s_axi_rready)
                    s_axi_rvalid <= 1'b0;
            end
        end
    end
endmodule
