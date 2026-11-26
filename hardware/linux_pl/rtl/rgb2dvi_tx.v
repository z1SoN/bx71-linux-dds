`timescale 1ns / 1ps

// Self-contained 7-series RGB24-to-TMDS (DVI/HDMI) transmitter with built-in
// hardware colorbar test pattern option for bring-up before Linux DRM starts.
module rgb2dvi_tx (
    input  wire        pix_clk,
    input  wire        ser_clk,       // 5x pix_clk, phase-aligned from same MMCM/PLL
    input  wire        rst_n,         // Active-low async/sync reset (MMCM locked & peripheral reset)
    input  wire [23:0] vid_data,      // [23:16]=R, [15:8]=G, [7:0]=B (or VDMA RBG -> match sw)
    input  wire        vid_hsync,
    input  wire        vid_vsync,
    input  wire        vid_active,
    input  wire        test_pat_en,   // 1 = override video with 8-bar SMPTE colorbars
    output wire        tmds_clk_p,
    output wire        tmds_clk_n,
    output wire [2:0]  tmds_data_p,
    output wire [2:0]  tmds_data_n
);
    // Synchronize reset into pixel clock domain.
    reg [2:0] rst_sync = 3'b111;
    always @(posedge pix_clk or negedge rst_n) begin
        if (!rst_n)
            rst_sync <= 3'b111;
        else
            rst_sync <= {rst_sync[1:0], 1'b0};
    end
    wire rst = rst_sync[2];

    // Optional hardware colorbar generator locked to incoming VTC timing.
    reg [11:0] h_pos;
    always @(posedge pix_clk) begin
        if (rst || !vid_active)
            h_pos <= 12'd0;
        else
            h_pos <= h_pos + 12'd1;
    end

    reg [23:0] bar_rgb;
    always @(*) begin
        case (h_pos[10:8])
            3'd0: bar_rgb = 24'hFFFFFF; // White
            3'd1: bar_rgb = 24'hFFFF00; // Yellow
            3'd2: bar_rgb = 24'h00FFFF; // Cyan
            3'd3: bar_rgb = 24'h00FF00; // Green
            3'd4: bar_rgb = 24'hFF00FF; // Magenta
            3'd5: bar_rgb = 24'hFF0000; // Red
            3'd6: bar_rgb = 24'h0000FF; // Blue
            3'd7: bar_rgb = 24'h181820; // Dark slate
        endcase
    end

    wire [23:0] rgb = test_pat_en ? bar_rgb : vid_data;
    wire [7:0]  ch_r = rgb[23:16];
    wire [7:0]  ch_g = rgb[15:8];
    wire [7:0]  ch_b = rgb[7:0];

    wire [9:0] tmds_ch0, tmds_ch1, tmds_ch2;

    // Channel 0 carries Blue + HSYNC/VSYNC during blanking.
    tmds_encoder enc_ch0 (
        .clk  (pix_clk),
        .rst  (rst),
        .din  (ch_b),
        .ctrl ({vid_vsync, vid_hsync}),
        .de   (vid_active),
        .dout (tmds_ch0)
    );

    // Channel 1 carries Green.
    tmds_encoder enc_ch1 (
        .clk  (pix_clk),
        .rst  (rst),
        .din  (ch_g),
        .ctrl (2'b00),
        .de   (vid_active),
        .dout (tmds_ch1)
    );

    // Channel 2 carries Red.
    tmds_encoder enc_ch2 (
        .clk  (pix_clk),
        .rst  (rst),
        .din  (ch_r),
        .ctrl (2'b00),
        .de   (vid_active),
        .dout (tmds_ch2)
    );

    // 10:1 DDR serializer helper instantiated for 3 data lanes + 1 clock lane.
    wire [9:0] lane_word [0:3];
    assign lane_word[0] = tmds_ch0;
    assign lane_word[1] = tmds_ch1;
    assign lane_word[2] = tmds_ch2;
    assign lane_word[3] = 10'b0000011111; // TMDS clock pattern

    wire [3:0] serial_out;
    wire [3:0] obuf_p, obuf_n;

    genvar i;
    generate
        for (i = 0; i < 4; i = i + 1) begin : gen_tmds_lane
            wire shift1, shift2;

            OSERDESE2 #(
                .DATA_RATE_OQ   ("DDR"),
                .DATA_RATE_TQ   ("SDR"),
                .DATA_WIDTH     (10),
                .SERDES_MODE    ("MASTER"),
                .TRISTATE_WIDTH (1)
            ) u_oserdes_master (
                .CLK      (ser_clk),
                .CLKDIV   (pix_clk),
                .RST      (rst),
                .OCE      (1'b1),
                .TCE      (1'b0),
                .D1       (lane_word[i][0]),
                .D2       (lane_word[i][1]),
                .D3       (lane_word[i][2]),
                .D4       (lane_word[i][3]),
                .D5       (lane_word[i][4]),
                .D6       (lane_word[i][5]),
                .D7       (lane_word[i][6]),
                .D8       (lane_word[i][7]),
                .SHIFTIN1 (shift1),
                .SHIFTIN2 (shift2),
                .OQ       (serial_out[i]),
                .TQ       (),
                .OFB      (),
                .TFB      (),
                .SHIFTOUT1(),
                .SHIFTOUT2(),
                .T1       (1'b0),
                .T2       (1'b0),
                .T3       (1'b0),
                .T4       (1'b0),
                .TBYTEIN  (1'b0),
                .TBYTEOUT ()
            );

            OSERDESE2 #(
                .DATA_RATE_OQ   ("DDR"),
                .DATA_RATE_TQ   ("SDR"),
                .DATA_WIDTH     (10),
                .SERDES_MODE    ("SLAVE"),
                .TRISTATE_WIDTH (1)
            ) u_oserdes_slave (
                .CLK      (ser_clk),
                .CLKDIV   (pix_clk),
                .RST      (rst),
                .OCE      (1'b1),
                .TCE      (1'b0),
                .D1       (1'b0),
                .D2       (1'b0),
                .D3       (lane_word[i][8]),
                .D4       (lane_word[i][9]),
                .D5       (1'b0),
                .D6       (1'b0),
                .D7       (1'b0),
                .D8       (1'b0),
                .SHIFTIN1 (1'b0),
                .SHIFTIN2 (1'b0),
                .OQ       (),
                .TQ       (),
                .OFB      (),
                .TFB      (),
                .SHIFTOUT1(shift1),
                .SHIFTOUT2(shift2),
                .T1       (1'b0),
                .T2       (1'b0),
                .T3       (1'b0),
                .T4       (1'b0),
                .TBYTEIN  (1'b0),
                .TBYTEOUT ()
            );

            OBUFDS #(
                .IOSTANDARD("TMDS_33")
            ) u_obufds (
                .I  (serial_out[i]),
                .O  (obuf_p[i]),
                .OB (obuf_n[i])
            );
        end
    endgenerate

    assign tmds_data_p = obuf_p[2:0];
    assign tmds_data_n = obuf_n[2:0];
    assign tmds_clk_p  = obuf_p[3];
    assign tmds_clk_n  = obuf_n[3];
endmodule
