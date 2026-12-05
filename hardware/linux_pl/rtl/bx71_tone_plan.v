// 一批最多 32 个同一采样时基、同一输出路由的频点。ARM 按频段写入，完成前不覆盖结果。
// 字地址 128..191 是相位步长的低、高字，192 是启动点数和状态。每点结果从字地址
// 1024+64*k 开始。先保存全帧积分和时间，再保存两个前缀，最后提交完成计数。
module bx71_tone_plan(
    input wire clk,rst_n,abort_job,allowed,
    input wire write,input wire [15:0] addr,input wire [31:0] data,
    input wire busy,done,error,
    output wire active,trigger,output reg [63:0] step,
    output wire [31:0] status,
    output wire [4:0] field,output wire exporting,
    input wire [31:0] stats,input wire [31:0] windows,
    input wire read,input wire [10:0] index,output reg [31:0] result
);
    localparam IDLE=0, SELECT=1, ISSUE=2, ACCEPT=3, WAIT_END=4, SAVE=5;
    reg [2:0] state;
    reg [5:0] length,complete,column;
    reg failed,finished;
    (* ram_style="distributed" *) reg [31:0] lo[0:31],hi[0:31];
    (* ram_style="block" *) reg [31:0] memory[0:2047];
    assign active=state!=IDLE;
    assign trigger=state==ISSUE;
    assign exporting=state==SAVE;
    assign field=column[4:0];
    assign status={21'd0,finished,failed,active,2'b0,complete};
    always @(posedge clk) begin
        if(write && !active && addr[15:6]==2)begin
            if(addr[0])hi[addr[5:1]]<=data;
            else lo[addr[5:1]]<=data;
        end
        if(exporting) memory[{complete[4:0],column}]<=column[5] ? windows : stats;
        if(read) result<=memory[index];
    end
    always @(posedge clk) begin
        if(!rst_n || abort_job) begin
            state<=IDLE;failed<=0;finished<=0;complete<=0;column<=0;
        end else case(state)
            IDLE: if(write && addr==192) begin
                complete<=0;finished<=0;failed<=0;
                if(!allowed || busy || data==0 || data>32) failed<=1;
                else begin length<=data[5:0];state<=SELECT;end
            end
            SELECT: begin
                step<={hi[complete[4:0]],lo[complete[4:0]]};
                state<=ISSUE;
            end
            ISSUE: state<=ACCEPT;
            ACCEPT: if(!busy)begin failed<=1;state<=IDLE;end else state<=WAIT_END;
            WAIT_END: if(error)begin failed<=1;state<=IDLE;end
                      else if(done)begin column<=0;state<=SAVE;end
            SAVE: begin
                column<=column+1;
                if(column==63)begin
                    complete<=complete+1;
                    if(complete+1==length)begin finished<=1;state<=IDLE;end
                    else state<=SELECT;
                end
            end
            default: begin state<=IDLE;failed<=1;end
        endcase
    end
endmodule
