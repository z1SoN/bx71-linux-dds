// 按输入时间顺序对照直接卷积，检查两路的相对延迟和负数舍入。
`timescale 1ns/1ps
module tb_halfband;
    bit clk=0,run=0,phase=0;
    always #5 clk=!clk;
    logic signed [31:0] x,y;
    wire signed [31:0] a,b;
    wire valid;
    bx71_halfband dut(clk,run,phase,1'b0,x,y,a,b,valid);
    integer c[0:30]='{-5,0,54,0,-210,0,581,0,-1335,0,2801,0,-6039,0,20537,32768,
                         20537,0,-6039,0,2801,0,-1335,0,581,0,-210,0,54,0,-5};
    integer xx[0:2060],yy[0:2060];
    longint signed u,v;
    integer t,j,k=0;
    function automatic integer round_clip(input longint signed z);
        longint signed l;
        begin
            l=(z+(z<0?32767:32768))>>>16;
            if(l>2147483647)round_clip=2147483647;
            else if(l< -64'sd2147483648)round_clip=32'sh80000000;
            else round_clip=l;
        end
    endfunction
    initial begin
        repeat(4)@(negedge clk);run=1;
        for(t=0;t<2060;t=t+1)begin
            phase=t%2;xx[t]=$urandom;yy[t]=$urandom;x=xx[t];y=yy[t];
            @(negedge clk);
            if(valid)begin
                u=0;v=0;
                for(j=0;j<31;j=j+1)begin
                    u=u+longint'(xx[30+k*2-j])*c[j];
                    v=v+longint'(yy[30+k*2-j])*c[j];
                end
                if(a!==round_clip(u) || b!==round_clip(v))$fatal(1,"sample %d %d,%d vs %d,%d",k,a,b,round_clip(u),round_clip(v));
                k=k+1;
            end
        end
        if(k!=1010)$fatal(1,"count %d",k);
        $display("HALFBAND_PASS samples=%0d",k);$finish;
    end
endmodule
