`ifndef BX71_NCO32_VH
`define BX71_NCO32_VH
// Q1.31 source. All waveforms share the same pipeline latency. The phase
// accumulator runs through mute and can be synchronously restarted by commit.
// 中文手册 @doc ../../../README.md
// V3.7 的每个输出通道各有一个振荡器。cfg 是六个 32 位配置字拼成的总线，pcm 是有符号 Q1.31 波形码。
// 读法：方括号取出一段二进制位，最高位写在左边。下方 <= 在上升沿读取旧值，结果在沿后一起更新。
module bx71_nco32 #(
    parameter [63:0] SEED_A = 64'hd1b54a32d192ed03,
    parameter [63:0] SEED_B = 64'h94d049bb133111eb
)(input wire clk,rst_n,sync,input wire [191:0] cfg,output reg signed [31:0] pcm);
    `define BX71_SINE32_LOCAL
    `include "sine32.vh"
    `undef BX71_SINE32_LOCAL
    // 一周分成 2^64 格。每拍加步长 K，只保留低 64 位，溢出恰好绕回下一周。
    // 高 32 位加初相位（同样按一周回绕），低 32 位留在 acc 中累积微小进位。
    reg [63:0] acc;
    wire [31:0] phase=acc[63:32]+cfg[159:128];
    // 最高位决定正负，下一位决定镜像。把四个象限折回第一象限，只需保存四分之一周期。
    wire [29:0] quadrant=phase[30] ? ~phase[29:0] : phase[29:0];
    reg [70:0] coeff;
    reg signed [20:0] u;
    reg signed [31:0] base;
    reg signed [44:0] slope;
    reg signed [31:0] square;
    reg signed [15:0] curve;
    reg signed [47:0] correction;
    reg signed [33:0] linear;
    reg signed [33:0] value;
    reg [31:0] p0,p1,p2,p3;
    reg signed [31:0] wave;
    reg signed [64:0] product;
    reg signed [33:0] biased;
    // 每个 NCO 用两条非零种子的 xorshift64 序列。只在需要抖动时推进，
    // 改频、重置相位或重新采集都不重播相同的噪声块。两路种子由实例独立指定。
    reg [63:0] rng_a, rng_b;
    wire [63:0] a1 = rng_a ^ (rng_a << 13);
    wire [63:0] a2 = a1 ^ (a1 >> 7);
    wire [63:0] b1 = rng_b ^ (rng_b << 17);
    wire [63:0] b2 = b1 ^ (b1 >> 7);
    // Output 只控制信号和直流偏置。TPDF 独立，关掉发生器也不暂停随机序列。
    wire dither = cfg[164];
    // 乘积低 31 位代表 1 LSB。两个 [0,1) 均匀量之差为三角分布，
    // 加 0.5 LSB 后再算术右移。最大偏置接近 +1.5 LSB，需要 33 位有符号数。
    reg signed [32:0] noisy_round;
    always @(posedge clk) begin
        if(!rst_n) begin
            rng_a <= SEED_A;
            rng_b <= SEED_B;
            noisy_round <= 33'sd1073741824;
        end else if(dither) begin
            rng_a <= a2 ^ (a2 << 17);
            rng_b <= b2 ^ (b2 << 13);
            noisy_round <= $signed({2'b00,rng_a[63:33]}) - $signed({2'b00,rng_b[63:33]}) + 33'sd1073741824;
        end
    end
    // 零激励的量化结果只可能是 -1、0、+1。取 noisy_round 算术右移 31 位的结果，
    // 与 biased 对齐一拍，关 GEN 时不会漏出前一拍的波形，也不会重复或跳过噪声码。
    reg signed [1:0] quiet_code;
    always @(posedge clk) quiet_code <= noisy_round[32:31];

    // 不加抖动时，正负半格均维持原先远离零的舍入方式。
    wire signed [32:0] rounding = dither ? noisy_round :
        (product[64] ? 33'sd1073741823 : 33'sd1073741824);
    // 增益原码非负，前补 0 防止 0x80000000 被当作负数。直流偏置是带符号的 Q1.31。
    wire signed [32:0] gain=$signed({1'b0,cfg[95:64]});
    wire signed [31:0] bias=cfg[127:96];
    wire signed [31:0] amp=value>2147483647 ? 32'sh7fffffff : value[31:0];
    always @(posedge clk) begin
        // 同步只清相位累加器，GEN 在末端选择激励或零激励。切换后流水线里仍有旧样本，不能立刻读首点。
        if(!rst_n || sync) acc<=0;
        else acc<=acc+cfg[63:0];
        // 四级寄存器让符号和其他波形与正弦插值对齐。高 9 位选 512 段，低 21 位减半段得到有符号偏移 u。
        p0<=phase; p1<=p0; p2<=p1; p3<=p2;
        coeff<=rom[quadrant[29:21]];
        u<={~quadrant[20],quadrant[19:0]};
        // 系数由 make_sine32.py 在每段中点求得。先算一次项和偏移平方，再从线性估计减去二次修正。
        // u 按 2^21 缩放，平方前截去 5 位，故两项分别右移 21 和 2×(21−5)=32 位。
        base<={1'b0,coeff[69:39]};
        slope<=$signed({1'b0,coeff[37:15]})*u;
        square<=$signed(u[20:5])*$signed(u[20:5]);
        curve<=$signed({1'b0,coeff[14:0]});
        linear<=base+((slope+45'sd1048576)>>>21);
        correction<=square*curve;
        value<=linear-((correction+48'sd2147483648)>>>32);
        // 波形编号 0/1/2/3 依次选正弦、方波、三角波、锯齿波。这里使用延迟后的相位 p3。
        case(cfg[161:160])
            0: wave<=p3[31] ? -amp : amp;
            1: wave<=p3[31] ? -32'sh7fffffff : 32'sh7fffffff;
            2: wave<=p3[31] ? {p3[30],~p3[29:0],1'b0} : {~p3[30],p3[29:0],1'b0};
            3: wave<={~p3[31],p3[30:0]};
        endcase
        // 增益相乘多出 31 位小数，按正负分别加舍入偏置，算术右移恢复量纲，再叠加直流。
        // 最后限制到有符号 32 位范围，超量程时削顶，不能直接截位导致正负翻转。
        product<=wave*gain;
        biased<=((product+rounding)>>>31)+bias;
        if(!rst_n) pcm<=0;
        else if(!cfg[162]) pcm<=dither ? {{30{quiet_code[1]}},quiet_code} : 32'd0;
        else if(biased>34'sd2147483647) pcm<=32'sh7fffffff;
        else if(biased< -34'sd2147483648) pcm<=32'sh80000000;
        else pcm<=biased[31:0];
    end
endmodule

`endif
