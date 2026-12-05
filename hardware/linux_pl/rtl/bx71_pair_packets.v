// 100 MHz side of the AMD clock-crossing FIFO. Each record contains a
// 64-bit sample index, 256 aligned Q31 pairs, and the same index as trailer.
// Index counts pairs from the first valid sample of this stream, plus one.
// 中文手册 @doc ../../../README.md
// FIFO 每次给出两路各 32 位的样本，打包器把它们送给 DMA。每包 258 个 64 位字，共 2064 字节。
// 首尾重复编号让 ARM 能检查两端是否一致，不能据此证明中间每个样本都正确。
module bx71_pair_packets(
    (* X_INTERFACE_INFO="xilinx.com:signal:clock:1.0 clk CLK" *)
    (* X_INTERFACE_PARAMETER="ASSOCIATED_BUSIF s_axis:m_axis, ASSOCIATED_RESET rst_n" *)
    input wire clk,
    (* X_INTERFACE_INFO="xilinx.com:signal:reset:1.0 rst_n RST" *)
    (* X_INTERFACE_PARAMETER="POLARITY ACTIVE_LOW" *)
    input wire rst_n,input wire [15:0] cap_len,
    input wire [63:0] s_axis_tdata,input wire s_axis_tvalid,output wire s_axis_tready,
    output wire [63:0] m_axis_tdata,output wire m_axis_tvalid,
    input wire m_axis_tready,output wire m_axis_tlast
);
    // pos 表示正在提供的位置。0 是包头，1 到 256 是样本，257 是包尾。8 位只能数到 255，故用 9 位。
    // first 是这包首对样本的编号，从 1 开始。更改包长还要同步驱动的长度、步幅和尾标下标。
    reg [8:0] pos;
    reg [63:0] first;
    // 复位解除且采集开关置位才能运行。停机遇到上升沿会丢弃半包，下次从编号 1 重新开始。
    wire run=rst_n && cap_len[15];
    wire data=pos>=1 && pos<=256;
    // 条件 ? A : B 是二选一。数据位置透传 FIFO，头尾都选择 first。last 仅标记包尾位置。
    assign m_axis_tdata=data ? s_axis_tdata : first;
    assign m_axis_tlast=pos==257;
    // 包头等首个有效样本到来才发，但发包头时不取走它。包尾不需要再等下一对样本。
    // ready 表示允许上游交出一对样本，只有数据位置且 DMA 能接收时才拉高。
    assign m_axis_tvalid=run && (m_axis_tlast || s_axis_tvalid);
    assign s_axis_tready=run && data && m_axis_tready;
    always @(posedge clk) begin
        if(!run) begin pos<=0;first<=1;end
        // 仅当上升沿同时看到有效和就绪才前进。持续运行时若 DMA 暂停，位置不动，数据区依赖上游保持数据。
        else if(m_axis_tvalid && m_axis_tready) begin
            // 尾字被接收后编号只加实际样本对数，头尾不计入时间轴。前三包编号应为 1、257、513。
            if(m_axis_tlast) begin first<=first+256;pos<=0;end
            else pos<=pos+1;
        end
    end
endmodule
