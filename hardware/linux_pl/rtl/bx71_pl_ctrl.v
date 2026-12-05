// BX71 J3 控制寄存器。0x00..08 标识，0x14/18 显示，0x20 双通道配置流，
// 0x28 抽取，0x2C 采集门控，0x30 忙和提交确认，0x34 触摸。空地址读零。
module bx71_pl_ctrl #(
    parameter [31:0] PL_VERSION      = 32'h0005_0200,
    parameter [31:0] PL_CAPABILITIES = 32'h0007_6BE8
) (
    (* X_INTERFACE_INFO = "xilinx.com:signal:clock:1.0 s_axi_aclk CLK" *)
    (* X_INTERFACE_PARAMETER = "ASSOCIATED_BUSIF s_axi:m_axis_dds_cfg, ASSOCIATED_RESET s_axi_aresetn" *)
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

    output wire [31:0] m_axis_dds_cfg_tdata,
    output reg         m_axis_dds_cfg_tvalid,
    input  wire        m_axis_dds_cfg_tready,

    // J3 彩条控制与跨时钟域锁定状态
    output reg         panel_test_pat_en,
    input  wire        panel_vid_locked,

    inout wire tp_scl, tp_sda, tp_int,
    output wire tp_rst_n,

    output reg  [31:0] dds_sample_div,
    output reg  [15:0] cap_len,
    input  wire        cap_busy,
    input  wire        cap_done_tog
);
    localparam [31:0] PL_MAGIC = 32'h4258_3732; // "BX72"

    // 0x34: bits 0..3 = SCL, SDA, INT, RESET_N. A one releases open-drain pins.
    reg [3:0] tp_drive;
    (* ASYNC_REG = "TRUE" *) reg [2:0] tp_meta, tp_sample;
    wire [2:0] tp_level;
        IOBUF scl_buf (.IO(tp_scl), .I(1'b0), .T(tp_drive[0]), .O(tp_level[0]));
        IOBUF sda_buf (.IO(tp_sda), .I(1'b0), .T(tp_drive[1]), .O(tp_level[1]));
        IOBUF int_buf (.IO(tp_int), .I(1'b0), .T(tp_drive[2]), .O(tp_level[2]));
        assign tp_rst_n = tp_drive[3];
    always @(posedge s_axi_aclk) begin
        tp_meta <= tp_level;
        tp_sample <= tp_meta;
    end

    reg [31:0] dds_config_word;
    reg        cap_done_latched;
    reg [5:0]  awaddr_lat;
    reg        aw_en;

    (* ASYNC_REG = "TRUE" *) reg [1:0] panel_locked_sync;
    (* ASYNC_REG = "TRUE" *) reg [1:0] cap_busy_sync;
    (* ASYNC_REG = "TRUE" *) reg [2:0] cap_done_sync;

    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            panel_locked_sync <= 2'b00;
            cap_busy_sync    <= 2'b00;
            cap_done_sync    <= 3'b000;
        end else begin
            panel_locked_sync <= {panel_locked_sync[0], panel_vid_locked};
            cap_busy_sync    <= {cap_busy_sync[0], cap_busy};
            cap_done_sync    <= {cap_done_sync[1:0], cap_done_tog};
        end
    end

    wire cap_done_pulse = cap_done_sync[2] ^ cap_done_sync[1];

    assign m_axis_dds_cfg_tdata = dds_config_word;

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
            tp_drive              <= 4'hf;
            panel_test_pat_en      <= 1'b1;            // 上电默认输出 J3 彩条
            dds_config_word          <= 32'd0;
            m_axis_dds_cfg_tvalid <= 1'b0;
            dds_sample_div        <= 32'd1;           // 默认 50 MSPS
            cap_len               <= 16'd2048;        // 默认抓 2048 点
            cap_done_latched      <= 1'b0;
        end else begin
            if (m_axis_dds_cfg_tvalid && m_axis_dds_cfg_tready) begin
                m_axis_dds_cfg_tvalid <= 1'b0;
            end
            if (cap_done_pulse) begin
                cap_done_latched <= 1'b1;
            end

            if (wr_en) begin
                case (awaddr_lat[5:2])
                    4'h5: begin // 0x14: J3_CTRL
                        if (s_axi_wstrb[0]) panel_test_pat_en <= s_axi_wdata[0];
                    end
                    4'h8: begin // 0x20: 双通道配置字
                        if (s_axi_wstrb[0]) dds_config_word[7:0]   <= s_axi_wdata[7:0];
                        if (s_axi_wstrb[1]) dds_config_word[15:8]  <= s_axi_wdata[15:8];
                        if (s_axi_wstrb[2]) dds_config_word[23:16] <= s_axi_wdata[23:16];
                        if (s_axi_wstrb[3]) dds_config_word[31:24] <= s_axi_wdata[31:24];
                        m_axis_dds_cfg_tvalid <= 1'b1;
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
                            cap_done_latched <= 1'b0;
                        end
                    end
                    4'hD: if (s_axi_wstrb[0]) tp_drive <= s_axi_wdata[3:0];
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
                    4'h5:    s_axi_rdata <= {31'd0, panel_test_pat_en};
                    4'h6:    s_axi_rdata <= {28'd0, cap_busy_sync[1], m_axis_dds_cfg_tready,
                                             1'b0, panel_locked_sync[1]};
                    4'h8:    s_axi_rdata <= dds_config_word;
                    4'hA:    s_axi_rdata <= dds_sample_div;
                    4'hB:    s_axi_rdata <= {16'd0, cap_len};
                    4'hC:    s_axi_rdata <= {29'd0, m_axis_dds_cfg_tvalid, cap_done_latched, cap_busy_sync[1]};
                    4'hD:    s_axi_rdata <= {28'd0, tp_drive[3], tp_sample};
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

