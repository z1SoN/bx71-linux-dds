`timescale 1ns/1ps
`include "bx71_nco32.vh"
// 用物理码而非 FFT 显示判断量化。零激励 TPDF 的 P(-1,0,+1) 为 1/8、3/4、1/8。
// 独立检查硬静音、两路独立、正负饱和、四分之一 LSB 的概率舍入和关断恢复。
module tb_tpdf;
    bit clk=0, rst_n=0;
    always #5 clk=~clk;
    logic [191:0] a=0,b=0;
    wire signed [31:0] x,y;
    bx71_nco32 ch1(clk,rst_n,1'b0,a,x);
    bx71_nco32 #(.SEED_A(64'h9e3779b97f4a7c15),.SEED_B(64'hbf58476d1ce4e5b9)) ch2(clk,rst_n,1'b0,b,y);
    // 参考路始终开启且输入为零。关 GEN 后逐拍比较，检查噪声连续性和直流泄漏。
    wire signed [31:0] quiet_ref;
    wire [191:0] reference = {27'd0,a[164],1'b0,1'b1,162'd0};
    bx71_nco32 zero_source(clk,rst_n,1'b0,reference,quiet_ref);
    integer i,sx,sy,xx,yy,xy;
    task settle; repeat(16) @(negedge clk); endtask
    initial begin
        settle(); rst_n=1; settle();
        repeat(64) begin @(negedge clk); if(x!==0 || y!==0) $fatal(1,"mute"); end
        a[164]=1; a[162]=1; a[161:160]=1; a[95:64]=32'h60000000; a[127:96]=32'h10000000;
        settle();
        if(x < 1000000000) $fatal(1,"test must start with driven output");
        a[162]=0; sx=0;
        repeat(8192) begin
            @(negedge clk);
            if(x!==quiet_ref || y!==0) $fatal(1,"GEN off must keep only TPDF");
            sx+=x*x;
        end
        if(sx<1800 || sx>2300) $fatal(1,"no TPDF with GEN off");
        a[164]=0;
        repeat(64) begin @(negedge clk); if(x!==0) $fatal(1,"both off"); end
        a=0; a[164]=1;
        a[162]=1; b[162]=1; b[164]=0; settle();
        sx=0;
        repeat(1024) begin @(negedge clk); if(y!==0) $fatal(1,"independent"); sx=sx+x*x; end
        if(sx<150) $fatal(1,"no random codes");
        b[164]=1; settle();
        sx=0;sy=0;xx=0;yy=0;xy=0;
        repeat(131072) begin
            @(negedge clk);
            if($isunknown(x) || $isunknown(y) || x < -1 || x > 1 || y < -1 || y > 1) $fatal(1,"non-Q31 output");
            sx+=x; sy+=y; xx+=x*x; yy+=y*y; xy+=x*y;
        end
        $display("TPDF samples=131072 sum=%0d,%0d energy=%0d,%0d cross=%0d",sx,sy,xx,yy,xy);
        if(sx < -1200 || sx>1200 || sy < -1200 || sy>1200 || xx<31500 || xx>34000 ||
           yy<31500 || yy>34000 || xy < -650 || xy>650) $fatal(1,"TPDF statistics");
        // 方波固定在正/负半周，增益 0.75 使目标码为 ±(1610612735.25)。
        a[161:160]=1; a[95:64]=32'h60000000; b=a; b[159]=1; settle();
        sx=0;sy=0;
        repeat(65536) begin @(negedge clk); sx+=x-1610612735; sy+=y+1610612735; end
        if(sx<15400 || sx>17300 || sy > -15400 || sy < -17300) $fatal(1,"fractional rounding");
        a[127:96]=32'h7fffffff; b[127:96]=32'h80000000; settle();
        repeat(128) begin @(negedge clk); if(x!==32'h7fffffff || y!==32'h80000000) $fatal(1,"saturation"); end
        a[164]=0; b[164]=0; a[127:96]=0; b[127:96]=0; settle();
        repeat(128) begin @(negedge clk); if(x!==1610612735 || y!==-1610612735) $fatal(1,"restore"); end
        $display("TEST_PASS"); $finish;
    end
endmodule
