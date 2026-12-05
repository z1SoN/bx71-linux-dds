// BX71 J3. Launch on the falling edge of the forwarded panel clock.
module rgb_j3 (
    input wire pix_clk, rst_n, test_pat_en,
    input wire [23:0] vid_data,
    input wire vid_active, vid_hsync, vid_vsync,
    output wire lcd_pclk,
    (* IOB = "TRUE" *) output reg [15:0] lcd_rgb,
    (* IOB = "TRUE" *) output reg lcd_de, lcd_hsync, lcd_vsync,
    output reg lcd_bl
);
    ODDR #(.DDR_CLK_EDGE("SAME_EDGE")) pclk_ddr (
        .C(pix_clk), .CE(1'b1), .D1(1'b0), .D2(1'b1), .Q(lcd_pclk), .R(1'b0), .S(1'b0));
    (* ASYNC_REG = "TRUE" *) reg [1:0] pattern;
    reg [9:0] x;
    wire [15:0] bars = x < 200 ? 16'hf800 : x < 400 ? 16'h07e0 :
                       x < 600 ? 16'h001f : 16'hffff;
    wire [15:0] pixel = {vid_data[23:19], vid_data[15:10], vid_data[7:3]};
    always @(posedge pix_clk) begin
        pattern <= {pattern[0], test_pat_en};
        lcd_de <= rst_n && vid_active;
        lcd_hsync <= !vid_hsync;
        lcd_vsync <= !vid_vsync;
        lcd_rgb <= vid_active ? (pattern[1] ? bars : pixel) : 16'd0;
        x <= rst_n && vid_active ? x + 1'b1 : 10'd0;
        if (!rst_n) lcd_bl <= 0;
        else if (vid_active) lcd_bl <= 1;
    end
endmodule
