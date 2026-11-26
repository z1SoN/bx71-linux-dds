`timescale 1ns / 1ps

// Standard DVI 1.0 / HDMI 8b/10b TMDS encoder (single color channel).
module tmds_encoder (
    input  wire       clk,
    input  wire       rst,
    input  wire [7:0] din,
    input  wire [1:0] ctrl,
    input  wire       de,
    output reg  [9:0] dout
);
    reg  signed [4:0] disparity;

    wire [3:0] n1_d = din[0] + din[1] + din[2] + din[3] +
                      din[4] + din[5] + din[6] + din[7];
    wire use_xnor = (n1_d > 4'd4) || (n1_d == 4'd4 && din[0] == 1'b0);

    wire [8:0] q_m;
    assign q_m[0] = din[0];
    assign q_m[1] = use_xnor ? ~(q_m[0] ^ din[1]) : (q_m[0] ^ din[1]);
    assign q_m[2] = use_xnor ? ~(q_m[1] ^ din[2]) : (q_m[1] ^ din[2]);
    assign q_m[3] = use_xnor ? ~(q_m[2] ^ din[3]) : (q_m[2] ^ din[3]);
    assign q_m[4] = use_xnor ? ~(q_m[3] ^ din[4]) : (q_m[3] ^ din[4]);
    assign q_m[5] = use_xnor ? ~(q_m[4] ^ din[5]) : (q_m[4] ^ din[5]);
    assign q_m[6] = use_xnor ? ~(q_m[5] ^ din[6]) : (q_m[5] ^ din[6]);
    assign q_m[7] = use_xnor ? ~(q_m[6] ^ din[7]) : (q_m[6] ^ din[7]);
    assign q_m[8] = ~use_xnor;

    wire [3:0] n1_qm = q_m[0] + q_m[1] + q_m[2] + q_m[3] +
                       q_m[4] + q_m[5] + q_m[6] + q_m[7];
    wire [3:0] n0_qm = 4'd8 - n1_qm;
    wire signed [4:0] diff_qm = $signed({1'b0, n1_qm}) - $signed({1'b0, n0_qm});

    // Pipeline stage 1 to ensure comfortable timing at 74.25-148.5 MHz pixel clocks.
    reg [8:0]        q_m_r;
    reg [1:0]        ctrl_r;
    reg              de_r;
    reg signed [4:0] diff_qm_r;

    always @(posedge clk) begin
        if (rst) begin
            q_m_r     <= 9'd0;
            ctrl_r    <= 2'd0;
            de_r      <= 1'b0;
            diff_qm_r <= 5'sd0;
        end else begin
            q_m_r     <= q_m;
            ctrl_r    <= ctrl;
            de_r      <= de;
            diff_qm_r <= diff_qm;
        end
    end

    always @(posedge clk) begin
        if (rst) begin
            dout      <= 10'b1101010100;
            disparity <= 5'sd0;
        end else if (!de_r) begin
            disparity <= 5'sd0;
            case (ctrl_r)
                2'b00:   dout <= 10'b1101010100;
                2'b01:   dout <= 10'b0010101011;
                2'b10:   dout <= 10'b0101010100;
                default: dout <= 10'b1010101011;
            endcase
        end else begin
            if (disparity == 5'sd0 || diff_qm_r == 5'sd0) begin
                dout[9]   <= ~q_m_r[8];
                dout[8]   <= q_m_r[8];
                dout[7:0] <= q_m_r[8] ? q_m_r[7:0] : ~q_m_r[7:0];
                if (q_m_r[8] == 1'b0)
                    disparity <= disparity - diff_qm_r;
                else
                    disparity <= disparity + diff_qm_r;
            end else if ((disparity > 5'sd0 && diff_qm_r > 5'sd0) ||
                         (disparity < 5'sd0 && diff_qm_r < 5'sd0)) begin
                dout[9]   <= 1'b1;
                dout[8]   <= q_m_r[8];
                dout[7:0] <= ~q_m_r[7:0];
                disparity <= disparity + (q_m_r[8] ? 5'sd2 : 5'sd0) - diff_qm_r;
            end else begin
                dout[9]   <= 1'b0;
                dout[8]   <= q_m_r[8];
                dout[7:0] <= q_m_r[7:0];
                disparity <= disparity - (q_m_r[8] ? 5'sd0 : 5'sd2) + diff_qm_r;
            end
        end
    end
endmodule
