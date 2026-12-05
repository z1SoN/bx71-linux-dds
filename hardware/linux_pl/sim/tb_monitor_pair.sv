`timescale 1ns/1ps
`include "bx71_stream.vh"

// 对照两条独立单路滤波器。检查每一拍的 valid 以及每一位输出，空拍时故意改变输入。
module tb_monitor_pair;
    bit clk, run, valid;
    always #5 clk = !clk;
    logic [31:0] x, y;
    logic [15:0] divisor, reciprocal;
    logic [6:0] shift;
    wire [63:0] data;
    wire ready, vx, vy;
    wire [31:0] rx, ry;
    bx71_pair_decimator dut(clk, run, valid, x, y, divisor, reciprocal, shift, data, ready,,);
    bx71_decimator #(.BITS(32)) ref_x(clk, run, valid, x, divisor, reciprocal, shift, rx, vx,,);
    bx71_decimator #(.BITS(32)) ref_y(clk, run, valid, y, divisor, reciprocal, shift, ry, vy,,);

    logic [63:0] delay1, delay2;
    bit v1, v2;
    integer outputs, total = 0;
    always @(posedge clk) begin
        if (!run) begin
            v1 <= 0;
            v2 <= 0;
            outputs <= 0;
            if (ready !== 0) $fatal(1, "output during reset");
        end else begin
            delay1 <= {ry,rx};
            delay2 <= delay1;
            v1 <= vx;
            v2 <= v1;
            if (vx !== vy || ready !== (divisor == 1 ? valid : v2))
                $fatal(1, "cadence D=%0d t=%0t", divisor, $time);
            if (ready) begin
                if (^data === 1'bx || data !== (divisor == 1 ? {y,x} : delay2))
                    $fatal(1, "D=%0d pair=%0d got=%h expected=%h", divisor, outputs, data, delay2);
                outputs <= outputs + 1;
                total <= total + 1;
            end
        end
    end

    task automatic check_rate(input integer d, pairs, input bit gaps);
        integer i, k, expected;
        real gain;
        begin
            run = 0;
            valid = 0;
            divisor = d;
            gain = $pow(1.0*d, 8.0);
            k = $rtoi($floor($ln(gain)/$ln(2.0) + 1e-9));
            shift = d == 1 ? 0 : k-1;
            reciprocal = $rtoi(65536.0*$pow(2.0,k)/gain + 0.5);
            repeat (3) @(negedge clk);
            run = 1;
            for (i=0; i<pairs; i++) begin
                valid = 1;
                x = i < pairs/4 ? 32'h80000000 : $urandom;
                y = i < pairs/2 ? 0 : $urandom;
                @(negedge clk);
                valid = 0;
                x = 'x;
                y = 'x;
                @(negedge clk);
                if (gaps && i%7 == 1) repeat (3) @(negedge clk);
            end
            repeat (30) @(negedge clk);
            expected = d == 1 ? pairs : pairs/d - 48;
            if (outputs != expected) $fatal(1, "D=%0d got %0d expected %0d", d, outputs, expected);
            $display("D=%0d pairs=%0d outputs=%0d gaps=%0d", d, pairs, outputs, gaps);
        end
    endtask

    initial begin
        check_rate(1, 512, 0);
        check_rate(2, 4096, 0);
        check_rate(3, 1601, 1);
        check_rate(5, 2000, 1);
        check_rate(8, 4096, 0);
        check_rate(50, 10000, 1);
        check_rate(260, 26000, 0);
        if ($test$plusargs("max_div")) check_rate(50000, 3200000, 0);
        // 在尚有 Y 待送时停止，再以不同分频开始。上一帧不能占据新帧的任一声道。
        valid = 1;
        @(negedge clk);
        check_rate(2, 3000, 1);
        check_rate(1, 256, 1);
        $display("MONITOR_PAIR_PASS total=%0d", total);
        $finish;
    end
    initial begin #80000000; $fatal(1, "timeout"); end
endmodule
