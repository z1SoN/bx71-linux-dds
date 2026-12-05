`ifndef BX71_STREAM_VH
`define BX71_STREAM_VH
// Eight-stage, programmable decimator. Modulo 2^(BITS+128) arithmetic covers
// signed BITS-wide input and D^8 for D <= 50000. All combs run at the new rate.
// The driver supplies floor(log2(D^8))-1 and Q16 2^floor(log2(D^8))/D^8.
module bx71_decimator #(parameter integer BITS=16, parameter PAIRED=0) (
    input wire clk, run, valid,
    input wire signed [BITS-1:0] sample,
    input wire [15:0] divisor, reciprocal,
    input wire [6:0] shift,
    output wire signed [BITS-1:0] result,
    output wire ready,
    output reg signed [38:0] wide, output wire wide_valid
);
    `include "cic_coeffs.vh"
    // 单路每次接收一个点。双路按 X0、Y0、X1、Y1 输入，valid 之间允许有空拍。
    // 第 i 级保存 LANES 份历史。仅有效输入才轮转，读出的最旧一份属于当前通道。
    localparam LANES = PAIRED ? 2 : 1;
    localparam WIDTH = BITS + 128;
    localparam WARMUP = 48 * LANES;
    reg [15:0] tick;
    reg second;
    wire decimate = valid && tick == divisor - 1;
    reg [7:0] comb_valid;
    wire [7:0] comb_enable = {comb_valid[6:0], decimate};
    wire signed [WIDTH-1:0] integral[0:8];
    wire signed [WIDTH-1:0] comb[0:8];
    assign integral[0] = sample;
    assign comb[0] = integral[8];

    // tick 的单位是样本对。两路必须在同一次抽取中一起通过。
    always @(posedge clk) begin
        if (!run || divisor <= 1) begin
            tick <= 0;
            second <= 0;
            comb_valid <= 0;
        end else begin
            if (valid && (!PAIRED || second)) tick <= decimate ? 0 : tick + 1'b1;
            if (valid) second <= !second;
            comb_valid <= comb_enable;
        end
    end

    genvar i;
    generate for (i=0; i<8; i=i+1) begin : cic
        reg signed [WIDTH-1:0] sum, delay_sample, difference;
        reg signed [WIDTH-1:0] older_sum, older_sample;
        wire signed [WIDTH-1:0] last_sample = PAIRED ? older_sample : delay_sample;
        assign integral[i+1] = PAIRED ? older_sum : sum;
        assign comb[i+1] = difference;
        always @(posedge clk) begin
            if (!run || divisor <= 1) begin
                sum <= 0;
                older_sum <= 0;
                delay_sample <= 0;
                older_sample <= 0;
                difference <= 0;
            end else begin
                if (valid) begin
                    older_sum <= sum;
                    sum <= integral[i+1] + integral[i];
                end
                if (comb_enable[i]) begin
                    older_sample <= delay_sample;
                    delay_sample <= comb[i];
                    difference <= comb[i] - last_sample;
                end
            end
        end
    end endgenerate

    // 双路把宽字取绝对值分两拍做，避免符号位扇出和 160 位进位链挤在同一拍。
    wire sign_bit = comb[8][WIDTH-1];
    wire [WIDTH-1:0] inverted = comb[8] ^ {WIDTH{sign_bit}};
    reg [WIDTH-1:0] inverted_q;
    reg sign_q, valid_q;
    always @(posedge clk) begin
        inverted_q <= inverted;
        sign_q <= sign_bit;
        valid_q <= run && comb_valid[7];
    end
    wire negate = PAIRED ? sign_q : sign_bit;
    wire magnitude_valid = PAIRED ? valid_q : comb_valid[7];
    reg [BITS+127:0] magnitude, coarse;
    reg [1:0] negative;
    wire [6:0] guard_shift = shift - 1'b1;
    wire [BITS+2:0] guarded = coarse >> guard_shift[3:0];
    wire signed [BITS+1:0] nearest = guarded[BITS+2:1] + guarded[0];
    // 精密支路保留 5 个额外小数位。符号和 coarse 均对应两拍前的 comb 输出。
    wire [39:0] extended = coarse >> guard_shift[3:0];
    wire signed [38:0] wide_abs = extended[39:1] + extended[0];
    always @(posedge clk) wide <= negative[1] ? -wide_abs : wide_abs;
    reg signed [BITS+1:0] normalized;
    reg signed [BITS+19:0] scaled;
    wire signed [17:0] gain = reciprocal == 0 ? 18'sd65536 : $signed({2'b00,reciprocal});
    reg [10:0] stage;
    assign wide_valid = stage[2];
    reg signed [BITS+1:0] taps[0:30*LANES];
    reg [287:0] coeff;
    reg signed [BITS+2:0] pairs[0:15];
    reg signed [BITS+20:0] product[0:15];
    reg signed [BITS+21:0] sum2[0:7];
    reg signed [BITS+22:0] sum4[0:3];
    reg signed [BITS+23:0] sum8[0:1];
    reg signed [BITS+24:0] sum16;
    reg [6:0] filled;
    integer j;
    always @(posedge clk) begin
        coeff <= fir_bank(divisor);
        if (!run) begin
            stage <= 0;
            filled <= 0;
        end else begin
            stage <= {stage[9:0],magnitude_valid};
            if (stage[10] && filled < WARMUP) filled <= filled + 1'b1;
        end
        // Preserve odd symmetry through the programmable CIC normalization.
        magnitude <= (PAIRED ? inverted_q : inverted) + negate;
        negative <= {negative[0],negate};
        coarse <= magnitude >> {guard_shift[6:4],4'b0};
        normalized <= negative[1] ? -nearest : nearest;
        scaled <= normalized * gain;
        if (stage[3]) begin
            taps[0] <= (scaled + (scaled[BITS+19] ? 36'sd32767 : 36'sd32768)) >>> 16;
            for (j=1; j<=30*LANES; j=j+1) taps[j] <= taps[j-1];
        end
        // 只配对同一通道的对称抽头。双路时相邻历史点相隔两个位置。
        pairs[0] <= taps[15*LANES];
        for (j=1; j<16; j=j+1) pairs[j] <= taps[(15-j)*LANES] + taps[(15+j)*LANES];
        for (j=0; j<16; j=j+1) product[j] <= pairs[j] * $signed(coeff[18*j+:18]);
        for (j=0; j<8; j=j+1) sum2[j] <= product[2*j] + product[2*j+1];
        for (j=0; j<4; j=j+1) sum4[j] <= sum2[2*j] + sum2[2*j+1];
        for (j=0; j<2; j=j+1) sum8[j] <= sum4[2*j] + sum4[2*j+1];
        sum16 <= sum8[0] + sum8[1];
    end
    wire signed [BITS+24:0] rounded = (sum16 + (sum16[BITS+24] ? 41'sd65535 : 41'sd65536)) >>> 17;
    localparam signed [BITS-1:0] MAX_VAL = {1'b0,{(BITS-1){1'b1}}};
    localparam signed [BITS-1:0] MIN_VAL = {1'b1,{(BITS-1){1'b0}}};
    wire [BITS-1:0] clipped = rounded > MAX_VAL ? MAX_VAL : rounded < MIN_VAL ? MIN_VAL : rounded[BITS-1:0];
    assign ready = run && (divisor == 1 ? valid : stage[10] && filled >= WARMUP);
    assign result = divisor == 1 ? sample : clipped;
endmodule

// 统一采集前端的监视器每两拍最多送一对 Q1.31。先锁存同拍的 Y，下一拍送入同一条流水线。
// D=1 直接返回原始对。D>1 等 Y 到齐后一起交付，比两条并行滤波器多两拍，吞吐不变。
`include "bx71_precision.vh"
module bx71_pair_decimator #(parameter PRECISION=0) (
    input wire clk, run, valid,
    input wire signed [31:0] x, y,
    input wire [15:0] divisor, reciprocal,
    input wire [6:0] shift,
    output wire [63:0] data,
    output wire ready, output wire [31:0] clips_x,clips_y
);
    reg [31:0] held_y, filtered_x;
    reg send_y, have_x;
    wire [31:0] filtered;
    wire filtered_valid;
    wire active = run && divisor > 1;

    always @(posedge clk) begin
        send_y <= active && valid;
        if (valid) held_y <= y;
        if (!active) have_x <= 0;
        else if (filtered_valid) begin
            have_x <= !have_x;
            if (!have_x) filtered_x <= filtered;
        end
    end

    // 固定带宽档使用中间采样率，保留旧协议的其它分频作为兼容路径。
    wire prec=PRECISION && (divisor==2 || divisor==12 || divisor==125 || divisor==312 || divisor==625);
    wire [15:0] c= !prec ? divisor : divisor==2 ? 1 : divisor==12 ? 3 :
                    divisor==125 ? 25 : divisor==312 ? 78 : 125;
    wire [6:0] bits= !prec ? shift : divisor==12 ? 7 : divisor==125 ? 32 : divisor==312 ? 45 : 50;
    wire signed [38:0] wide;
    wire wv;
    bx71_decimator #(.BITS(32), .PAIRED(1)) filter_pair (
        .clk(clk), .run(active), .valid(valid || send_y), .sample(send_y ? held_y : x),
        .divisor(c), .reciprocal(reciprocal), .shift(bits),
        .result(filtered), .ready(filtered_valid), .wide(wide), .wide_valid(wv)
    );
    wire [63:0] precise_data;
    wire precise_valid;
    bx71_precision final_fir(clk,active && prec,divisor,
        divisor==2 ? valid || send_y : wv,
        divisor==2 ? $signed({{2{send_y ? held_y[31] : x[31]}},send_y ? held_y : x,5'b0}) : wide,
        precise_data,precise_valid,clips_x,clips_y);
    assign ready = run && (divisor == 1 ? valid : prec ? precise_valid : have_x && filtered_valid);
    assign data = divisor == 1 ? {y,x} : prec ? precise_data : {filtered,filtered_x};
endmodule

// 256 PCM samples per descriptor. Two equal sequence stamps guard against
// reading a block while DMA wraps. An overflow marks all later packets.
module bx71_packets(
    input wire clk, run, valid,
    input wire [15:0] sample,
    output wire [31:0] data,
    output wire last, output wire available, input wire accept,
    output reg done, output reg overflow
);
    (* ram_style="distributed" *) reg [31:0] fifo[0:63];
    reg [6:0] wr, rd;
    reg [15:0] even;
    reg half;
    reg [30:0] number;
    reg [7:0] position;
    wire full = wr == {~rd[6],rd[5:0]};
    wire empty = wr == rd;
    wire payload = position >= 1 && position <= 128;
    reg [31:0] header;
    assign data = payload ? fifo[rd[5:0]] : header;
    assign last = position == 129;
    assign available = run && (last || !empty);
    always @(posedge clk) begin
        if (!run) begin
            wr <= 0;
            rd <= 0;
            half <= 0;
            overflow <= 0;
            number <= 1;
            header <= 1;
            position <= 0;
            done <= 0;
        end else begin
            if (valid) begin
                half <= !half;
                if (!half) even <= sample;
                else if (!full) begin
                    fifo[wr[5:0]] <= {sample,even};
                    wr <= wr + 1'b1;
                end else overflow <= 1;
            end
            if (available && accept) begin
                if (payload) rd <= rd + 1'b1;
                if (last) begin
                    position <= 0;
                    number <= number + 1'b1;
                    header <= {overflow,number + 1'b1};
                    done <= !done;
                end else position <= position + 1'b1;
            end
        end
    end
endmodule

`endif
