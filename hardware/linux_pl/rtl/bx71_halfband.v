// 100 MS/s 同步双路在第一次二抽一之前限带。只处理监视流，有限记录保留原码。
// 31 抽头 Kaiser 半带窗(beta=7.5)，非零偶数抽头成对折叠，中心系数为 1/2。
// 共用一组 8 路乘法器。先算 X，下一拍 Y 的取数地址后移一位，对应同一个采样时刻。
module bx71_halfband(
    input wire clk,run,phase,precision,
    input wire signed [31:0] x,y,
    output reg signed [31:0] ox,oy,
    output reg valid
);
    reg signed [31:0] hx[0:31],hy[0:31];
    reg signed [32:0] folded[0:7];
    reg signed [64:0] mul[0:7],product[0:7];
    reg signed [65:0] l1[0:3];
    reg signed [66:0] l2[0:1];
    reg signed [67:0] edges,mid[0:5],total;
    reg signed [68:0] biased;
    // 系数和严格等于 65536，直流增益为 1。
    function signed [15:0] coefficient;
        input integer k;
        case(k)
            0:coefficient=-5; 1:coefficient=54; 2:coefficient=-210; 3:coefficient=581;
            4:coefficient=-1335; 5:coefficient=2801; 6:coefficient=-6039; default:coefficient=20537;
        endcase
    endfunction
    // 五档精密通带上限 5 MHz。其它模式沿用原半带，左移 15 位精确对齐 Q31。
    function signed [31:0] narrow;
        input integer k;
        case(k)
            0:narrow=-9834; 1:narrow=155498; 2:narrow=-1191098; 3:narrow=5918343;
            4:narrow=-21695901; 5:narrow=64329856; 6:narrow=-174230110; default:narrow=663594158;
        endcase
    endfunction
    reg signed [31:0] weights[0:7];
    reg [5:0] fill;
    reg [7:0] tag;
    reg signed [31:0] first;
    reg first_valid;
    wire signed [36:0] rounded=biased[67:31];
    wire signed [31:0] sample=rounded>2147483647 ? 32'sh7fffffff :
        rounded < -37'sd2147483648 ? 32'sh80000000 : rounded[31:0];
    integer k;
    always @(posedge clk) begin
        hx[0]<=x;hy[0]<=y;
        for(k=1;k<32;k=k+1)begin hx[k]<=hx[k-1];hy[k]<=hy[k-1];end
        for(k=0;k<8;k=k+1)begin
            if(phase)folded[k]<=$signed(hx[2*k])+$signed(hx[30-2*k]);
            else folded[k]<=$signed(hy[2*k+1])+$signed(hy[31-2*k]);
            weights[k]<=precision ? narrow(k) : ($signed(coefficient(k))<<<15);
            mul[k]<=folded[k]*weights[k];
            product[k]<=mul[k];
        end
        if(phase)mid[0]<=$signed(hx[15])<<<30;
        else mid[0]<=$signed(hy[16])<<<30;
        for(k=1;k<6;k=k+1)mid[k]<=mid[k-1];
        for(k=0;k<4;k=k+1)l1[k]<=product[2*k]+product[2*k+1];
        l2[0]<=l1[0]+l1[1];l2[1]<=l1[2]+l1[3];
        edges<=l2[0]+l2[1];
        total<=edges+mid[5];
        biased<=total+(total[67] ? 69'sd1073741823 : 69'sd1073741824);
        valid<=0;
        if(!run)begin fill<=0;tag<=0;first_valid<=0;end
        else begin
            if(fill<32)fill<=fill+1;
            tag<={tag[6:0],phase && fill>=31};
            first_valid<=tag[7];
            if(tag[7])first<=sample;
            if(first_valid)begin ox<=first;oy<=sample;valid<=1;end
        end
    end
endmodule
