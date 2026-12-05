`timescale 1ns/1ps
// 以全宽有符号数独立累计。覆盖最坏正功率、负互相关、断续输入和流水中途清零。
module tb_integrator;
    bit clk, clear, valid;
    always #5 clk = !clk;
    logic signed [31:0] x, y, ri, rq;
    wire signed [95:0] xx, yy, xi, xq, yi, yq, sx, sy;
    wire signed [31:0] xmin, xmax, ymin, ymax;
    bx71_integrator dut(clk,clear,valid,x,y,ri,rq,xx,yy,xi,xq,yi,yq,sx,sy,xmin,xmax,ymin,ymax);
    logic signed [95:0] exx, eyy, exi, exq, eyi, eyq, esx, esy;
    logic signed [31:0] xlo, xhi, ylo, yhi;
    always @(posedge clk) begin
        if (clear) begin
            exx=0; eyy=0; exi=0; exq=0; eyi=0; eyq=0; esx=0; esy=0;
            xlo=32'sh7fffffff; ylo=xlo; xhi=32'sh80000000; yhi=xhi;
        end else if (valid) begin
            exx += x*x; exi += x*ri; exq += x*rq; esx += x;
            eyy += y*y; eyi += y*ri; eyq += y*rq; esy += y;
            if (x<xlo) xlo=x;
            if (x>xhi) xhi=x;
            if (y<ylo) ylo=y;
            if (y>yhi) yhi=y;
        end
    end
    task automatic verify;
        valid=0;
        repeat (3) @(negedge clk);
        if ({xx,yy,xi,xq,yi,yq,sx,sy} !== {exx,eyy,exi,exq,eyi,eyq,esx,esy})
            $fatal(1,"sum mismatch xx=%h expected=%h xi=%h expected=%h",xx,exx,xi,exi);
        if ({xmin,xmax,ymin,ymax} !== {xlo,xhi,ylo,yhi}) $fatal(1,"extrema mismatch");
    endtask
    initial begin
        clear=1;
        @(negedge clk);
        clear=0; valid=1;
        x=32'sh80000000; y=32'sh7fffffff; ri=x; rq=y;
        repeat (16384) @(negedge clk);
        verify();
        if (xx !== (96'sd1 <<< 76) || sx !== -(96'sd1 <<< 45)) $fatal(1,"full scale");
        clear=1; @(negedge clk);
        clear=0; valid=1; repeat (2) @(negedge clk);
        clear=1; @(negedge clk);
        clear=0;
        repeat (20000) begin
            valid=($urandom%3 != 0);
            x=$urandom; y=$urandom; ri=$urandom; rq=$urandom;
            @(negedge clk);
        end
        verify();
        $display("INTEGRATOR_PASS");
        $finish;
    end
    initial begin #500000; $fatal(1,"timeout"); end
endmodule
