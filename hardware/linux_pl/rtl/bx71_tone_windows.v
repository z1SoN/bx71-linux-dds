// 双路共用积分器。每路只保留前两个分界的前缀和，最后一段由全长减去前缀得到。
// 分界按各自的有效样点编号设置。延迟夹具的前八个空样点只在时间轴上占位。
// 原码和下一拍可读，乘积和再晚三拍。即使分频产生空拍也按时钟传播边界标签。
module bx71_tone_windows(
    input wire clk,clear,valid,
    input wire [14:0] pos,
    input wire [31:0] cut_x,cut_y,
    input wire signed [95:0] xi,xq,yi,yq,sx,sy,
    input wire [4:0] index,
    output wire [31:0] data
);
    wire [14:0] end_pos=pos+1;
    wire [3:0] hit={end_pos==cut_y[30:16],end_pos==cut_y[14:0],
                    end_pos==cut_x[30:16],end_pos==cut_x[14:0]};
    reg [3:0] t0,t1,t2,t3;
    always @(posedge clk) begin
        if(clear) begin t0<=0;t1<=0;t2<=0;t3<=0;end
        else begin t0<=valid ? hit : 4'b0;t1<=t0;t2<=t1;t3<=t2;end
    end
    wire [1023:0] words;
    genvar k;
    generate for(k=0;k<4;k=k+1) begin : cuts
        reg signed [45:0] sum;
        reg signed [77:0] i,q;
        always @(posedge clk) begin
            if(t0[k]) sum<=k<2 ? sx[45:0] : sy[45:0];
            if(t3[k]) begin
                i<=k<2 ? xi[77:0] : yi[77:0];
                q<=k<2 ? xq[77:0] : yq[77:0];
            end
        end
        assign words[256*k+:256]={{18{sum[45]}},sum,{18{q[77]}},q,{18{i[77]}},i};
    end endgenerate
    assign data=words[index*32+:32];
endmodule
