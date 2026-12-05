`timescale 1ns/1ps
`include "bx71_stream.vh"
// 整条监视链用满幅、异频双通道和第一折叠带验证。只在最终 DMA 有效时取样。
module tb_precision;
    bit clk,run,phase;
    always #5 clk=!clk;
    logic signed [31:0] x,y;
    logic [15:0] d;
    wire signed [31:0] a,b;
    wire v,ready;
    wire [63:0] data;
    wire [31:0] cx,cy;
    bx71_halfband hb(clk,run,phase,1'b1,x,y,a,b,v);
    bx71_pair_decimator #(.PRECISION(1)) dut(clk,run,v,a,b,d,16'd0,7'd0,data,ready,cx,cy);
    integer t,k,prev;
    real px,py,ax,bx,ay,by,xx,yy,amp,err;
    task automatic check(input integer div);
        begin
            run=0;phase=0;d=div;repeat(16)@(negedge clk);
            run=1;k=0;ax=0;bx=0;ay=0;by=0;
            // X 为通带相干满幅，Y 在首次折叠带，5 MHz 档使用 0.1875 Fs。
            for(t=0;t<2*div*340 && k<128;t=t+1)begin
                phase=t%2;
                px=6.283185307179586*(7.0/128)*t/(2*div);
                py=6.283185307179586*(div==2 ? 0.8125 : 0.765625)*t/(2*div);
                x=$rtoi(2147483647.0*$sin(px));y=$rtoi(1717986918.0*$cos(py));
                @(negedge clk);
                if(ready)begin
                    if($isunknown(data) || (k>0 && t-prev!=2*div))$fatal(1,"invalid pair D=%d t=%d",div,t);
                    prev=t;
                    xx=$itor($signed(data[31:0]))/2147483648.0;
                    yy=$itor($signed(data[63:32]))/2147483648.0;
                    ax=ax+xx*$cos(6.283185307179586*7*k/128);
                    bx=bx+xx*$sin(6.283185307179586*7*k/128);
                    ay=ay+yy*$cos(6.283185307179586*(div==2 ? 24 : 30)*k/128);
                    by=by+yy*$sin(6.283185307179586*(div==2 ? 24 : 30)*k/128);
                    k=k+1;
                end
            end
            amp=$sqrt(ax*ax+bx*bx)/64;err=$sqrt(ay*ay+by*by)/51.2;
            $display("D=%d count=%d gain=%.10f alias=%.12f clips=%d,%d",div,k,amp,err,cx,cy);
            if(k!=128 || amp<0.999998 || amp>1 || err>3.16228e-8 || cx!=0 || cy!=0)$fatal(1,"out of limits D=%d",div);
        end
    endtask
    // 过载正对照。X 的双极性阶跃应产生 FIR 过冲，Y 全零不得计数或串入 X。
    task automatic overload;
        begin
            run=0;phase=0;d=2;repeat(16)@(negedge clk);
            run=1;y=0;k=0;
            for(t=0;t<4096;t=t+1)begin
                phase=t%2;x=t[8] ? 32'h7fffffff : 32'h80000000;
                @(negedge clk);
                if(ready)begin
                    if(data[63:32]!==0)$fatal(1,"channel leak");
                    if(data[31:0]==32'h7fffffff || data[31:0]==32'h80000000)k=k+1;
                end
            end
            if(cx==0 || cy!=0 || cx!=k)$fatal(1,"saturation count %d %d %d",cx,cy,k);
            $display("OVERLOAD_PASS rails=%d",k);
            run=0;repeat(3)@(negedge clk);
            if(cx!==0 || cy!==0 || ready!==0)$fatal(1,"restart");
        end
    endtask
    initial begin
        overload();
        check(2);check(12);check(125);check(312);check(625);
        $display("PRECISION_DECIM_PASS");$finish;
    end
endmodule

