// @doc ../../../README.md
// 末级只计算抽取相位。X/Y 共用 12 个对称乘法器，每个输出对占 4 或 10 拍。
// 输入为带保护位的 Q36，FIR 系数 Q32，最后一次舍入到 DMA 的 Q31。
module bx71_precision(
    input wire clk,run,input wire [15:0] d,input wire valid,input wire signed [38:0] sample,
    output reg [63:0] data,output reg ready,output reg [31:0] clips_x,clips_y
);
    `include "precision_coeffs.vh"
    wire fast=d==2;
    wire [2:0] ratio=fast ? 2 : (d==12 || d==312) ? 4 : 5;
    wire [4:0] base=fast ? 0 : d==12 ? 5 : d==125 ? 10 : d==312 ? 15 : 20;
    reg lane;
    reg [38:0] held;
    reg [2:0] tick;
    reg [7:0] fill;
    reg [77:0] history[0:118],snapshot[0:118];
    reg [3:0] phase;
    wire launch=valid && lane && tick==ratio-1 && fill>=(fast ? 47 : 132);
    wire last=phase[3:1]==(fast ? 1 : 4);
    integer i,m;
    // 先锁存完整双路窗口，后续乘加不受下一对到达影响。预热覆盖 CIC 和全窗。
    always @(posedge clk) begin
        if(!run)begin lane<=0;tick<=0;fill<=0;phase<=15;end
        else begin
            if(valid)begin
                lane<=!lane;
                if(!lane)held<=sample;
                else begin
                    history[0]<={sample,held};
                    for(i=1;i<119;i=i+1)history[i]<=history[i-1];
                    tick<=tick==ratio-1 ? 0 : tick+1'b1;
                    if(fill<140)fill<=fill+1'b1;
                end
            end
            if(launch)begin
                for(i=0;i<119;i=i+1)snapshot[i]<=history[i];
                phase<=0;
            end else if(phase!=15)phase<=last && phase[0] ? 15 : phase+1'b1;
        end
    end
    reg [395:0] coeff,coeff1,coeff2;
    reg [77:0] l[0:11],r[0:11];
    reg signed [38:0] a[0:11],b[0:11];
    reg signed [39:0] pair_sum[0:11];
    reg signed [72:0] mul[0:11],product[0:11],pipe[0:11];
    reg signed [73:0] z2[0:5];
    reg signed [74:0] z4[0:2];
    reg signed [75:0] z8,tail;
    reg signed [76:0] partial;
    reg lane1;
    reg [9:0] active,first,finish,right;
    // 每一组选择 12 对。中心项只有一个样点，右侧置零。
    genvar j;
    generate for(j=0;j<12;j=j+1)begin: select_pair
        always @(posedge clk)begin
            case(phase[3:1])
                0:begin l[j]<=snapshot[j]; r[j]<=fast ? snapshot[46-j] : snapshot[118-j];end
                1:begin l[j]<=snapshot[12+j]; r[j]<=fast ? (j==11 ? 0 : snapshot[34-j]) : snapshot[106-j];end
                2:begin l[j]<=snapshot[24+j]; r[j]<=snapshot[94-j];end
                3:begin l[j]<=snapshot[36+j]; r[j]<=snapshot[82-j];end
                default:begin l[j]<=snapshot[48+j]; r[j]<=j==11 ? 0 : snapshot[70-j];end
            endcase
            a[j]<=lane1 ? l[j][77:39] : l[j][38:0];
            b[j]<=lane1 ? r[j][77:39] : r[j][38:0];
            pair_sum[j]<=a[j]+b[j];
            mul[j]<=pair_sum[j]*$signed(coeff2[33*j+:33]);
            product[j]<=mul[j];
            pipe[j]<=product[j];
        end
    end endgenerate
    always @(posedge clk)begin
        coeff<=precision_bank(base+phase[3:1]);coeff1<=coeff;coeff2<=coeff1;
        lane1<=phase[0];
        for(m=0;m<6;m=m+1)z2[m]<=pipe[2*m]+pipe[2*m+1];
        for(m=0;m<3;m=m+1)z4[m]<=z2[2*m]+z2[2*m+1];
        z8<=z4[0]+z4[1];tail<=z4[2];
        partial<=z8+tail;
        active<=run ? {active[8:0],phase!=15} : 0;
        first<={first[8:0],phase[3:1]==0};
        finish<={finish[8:0],last};
        right<={right[8:0],phase[0]};
    end
    // X、Y 的部分和交替返回。两拍反馈保持同一声道，避免声道串扰。
    reg signed [79:0] acc,prev,biased;
    reg done,done_q,which,which_q;
    reg [31:0] low;
    wire signed [42:0] rounded=biased[79:37];
    wire high=rounded>43'sd2147483647;
    wire bottom=rounded< -43'sd2147483648;
    wire [31:0] code=high ? 32'h7fffffff : bottom ? 32'h80000000 : rounded[31:0];
    always @(posedge clk)begin
        prev<=acc;
        acc<=first[9] ? $signed(partial) : prev+partial;
        biased<=acc+(acc[79] ? 80'sd68719476735 : 80'sd68719476736);
        done<=run && active[9] && finish[9];done_q<=run && done;
        which<=right[9];which_q<=which;
        ready<=run && done_q && which_q;
        if(!run)begin clips_x<=0;clips_y<=0;end
        else if(done_q)begin
            if(which_q)begin
                data<={code,low};
                if((high || bottom) && !(&clips_y))clips_y<=clips_y+1'b1;
            end else begin
                low<=code;
                if((high || bottom) && !(&clips_x))clips_x<=clips_x+1'b1;
            end
        end
    end
endmodule

