// 有限记录的两路 Q1.31 统计。每拍可接收一对，最后一对经过 3 拍乘法流水才计入。
// bx71_fabric 的 legal 限制一帧最多 2^14 对。统计寄存器仍按 96 位有符号数读回。
module bx71_integrator (
    input wire clk, clear, valid,
    input wire signed [31:0] x, y, ri, rq,
    output wire signed [95:0] xx, yy, xi, xq, yi, yq, sx, sy,
    output reg signed [31:0] xmin, xmax, ymin, ymax
);
    // 最坏 (-2^31)^2 × 2^14 = +2^76，故乘积和要 78 位，少一位就会变负。
    // 原码和的最小值是 -2^45。只在读出时作符号扩展，避免把 96 位进位链带进反馈。
    localparam COUNT_BITS = 14;
    localparam SUM_BITS = 32 + COUNT_BITS;
    localparam POWER_BITS = 64 + COUNT_BITS;
    reg signed [SUM_BITS-1:0] sum_x, sum_y;
    reg signed [POWER_BITS-1:0] power_x, power_y, sum_xi, sum_xq, sum_yi, sum_yq;
    assign sx = sum_x;
    assign sy = sum_y;
    assign xx = power_x;
    assign yy = power_y;
    assign xi = sum_xi;
    assign xq = sum_xq;
    assign yi = sum_yi;
    assign yq = sum_yq;

    reg signed [31:0] a, b, c, d;
    reg signed [63:0] m_xx, m_yy, m_xi, m_xq, m_yi, m_yq;
    reg signed [63:0] r_xx, r_yy, r_xi, r_xq, r_yi, r_yq;
    reg [2:0] tag;
    always @(posedge clk) begin
        a <= x; b <= y; c <= ri; d <= rq;
        m_xx <= a*a; m_xi <= a*c; m_xq <= a*d;
        m_yy <= b*b; m_yi <= b*c; m_yq <= b*d;
        r_xx <= m_xx; r_xi <= m_xi; r_xq <= m_xq;
        r_yy <= m_yy; r_yi <= m_yi; r_yq <= m_yq;

        if (clear) begin
            tag <= 0;
            power_x <= 0; sum_xi <= 0; sum_xq <= 0; sum_x <= 0;
            power_y <= 0; sum_yi <= 0; sum_yq <= 0; sum_y <= 0;
            xmin <= 32'sh7fffffff; xmax <= 32'sh80000000;
            ymin <= 32'sh7fffffff; ymax <= 32'sh80000000;
        end else begin
            // 原码在入口处累计，乘积由同样延迟的 valid 控制，空拍和清零前的数据均不累加。
            tag <= {tag[1:0], valid};
            if (valid) begin
                sum_x <= sum_x + x;
                sum_y <= sum_y + y;
                if (x < xmin) xmin <= x;
                if (x > xmax) xmax <= x;
                if (y < ymin) ymin <= y;
                if (y > ymax) ymax <= y;
            end
            if (tag[2]) begin
                power_x <= power_x + r_xx;
                power_y <= power_y + r_yy;
                sum_xi <= sum_xi + r_xi;
                sum_xq <= sum_xq + r_xq;
                sum_yi <= sum_yi + r_yi;
                sum_yq <= sum_yq + r_yq;
            end
        end
    end
endmodule
