`timescale 1ns/1ps
// 双通道同钟链路。由 AXI-Lite 发真实配置，末端用 DMA 接收时的包格式核对。
module tb_unified_capture;
    bit clk, rst_n, write, read_status, ready;
    always #5 clk = !clk;
    bit [5:0] address;
    bit [31:0] word_in;
    wire awready, wready, bvalid, rvalid;
    wire [31:0] status, cfg_data, sample_div;
    wire [15:0] cap_len;
    wire busy, ack, cfg_valid, cfg_ready, fifo_n;
    wire [63:0] raw, queued, packet;
    wire put, space, present, pop, valid, last;

    bx71_pl_ctrl ctrl(
        .s_axi_aclk(clk), .s_axi_aresetn(rst_n),
        .s_axi_awvalid(write), .s_axi_awaddr(address), .s_axi_awready(awready),
        .s_axi_wvalid(write), .s_axi_wdata(word_in), .s_axi_wstrb(4'hf), .s_axi_wready(wready),
        .s_axi_bvalid(bvalid), .s_axi_bready(1'b1),
        .s_axi_araddr(6'h30), .s_axi_arvalid(read_status), .s_axi_rvalid(rvalid),
        .s_axi_rready(1'b1), .s_axi_rdata(status),
        .panel_vid_locked(1'b0),
        .m_axis_dds_cfg_tdata(cfg_data), .m_axis_dds_cfg_tvalid(cfg_valid), .m_axis_dds_cfg_tready(cfg_ready),
        .dds_sample_div(sample_div), .cap_len(cap_len), .cap_busy(busy), .cap_done_tog(ack));

    bx71_fabric fabric(
        .s_axi_aclk(clk), .s_axi_aresetn(rst_n),
        .s_axi_awaddr(18'd0), .s_axi_awvalid(1'b0), .s_axi_wvalid(1'b0), .s_axi_wdata(0),
        .s_axi_wstrb(4'd0), .s_axi_bready(1'b1), .s_axi_arvalid(1'b0), .s_axi_araddr(18'd0), .s_axi_rready(1'b1),
        .s_axis_cfg_tdata(cfg_data), .s_axis_cfg_tvalid(cfg_valid), .s_axis_cfg_tready(cfg_ready),
        .s_axis_feed_tdata(64'd0), .s_axis_feed_tvalid(1'b0), .s_axis_feed_tlast(1'b0), 
        .sample_div(sample_div), .cap_len(cap_len), .cap_busy(busy), .cap_done_tog(ack), .fifo_reset_n(fifo_n),
        .m_axis_cap_tdata(raw), .m_axis_cap_tvalid(put), .m_axis_cap_tready(space));

    bx71_test_fifo fifo(
        .s_axis_aclk(clk), .s_axis_aresetn(fifo_n),
        .s_axis_tvalid(put), .s_axis_tready(space), .s_axis_tdata(raw),
        .m_axis_tvalid(present), .m_axis_tready(pop), .m_axis_tdata(queued));
    bx71_pair_packets packets(
        .clk(clk), .rst_n(rst_n), .cap_len(cap_len),
        .s_axis_tvalid(present), .s_axis_tready(pop), .s_axis_tdata(queued),
        .m_axis_tvalid(valid), .m_axis_tready(ready), .m_axis_tdata(packet), .m_axis_tlast(last));

    task automatic store(input bit [5:0] addr, input bit [31:0] value);
        @(negedge clk);
        address = addr;
        word_in = value;
        write = 1;
        do @(posedge clk); while (!(awready && wready));
        @(negedge clk);
        write = 0;
        if (!bvalid) $fatal(1, "missing write response");
    endtask

    integer accepted = 0;
    always @(posedge clk) if (cfg_valid && cfg_ready) accepted <= accepted + 1;

    task automatic configure(input bit [15:0] x, y);
        bit [15:0] halfword;
        integer before_count;
        before_count = accepted;
        store(6'h30, 1);
        for (int i=0; i<24; i++) begin
            // 两路均置零增益，只用有符号偏置，保证整包每个字有唯一的已知期望。
            case (i)
                7: halfword = x;
                19: halfword = y;
                10,22: halfword = 4;
                default: halfword = 0;
            endcase
            store(6'h20, {8'ha5, i[7:0], halfword});
            if (ctrl.cap_done_latched) $fatal(1, "early commit");
        end
        store(6'h20, 32'ha5ff0003);
        repeat (6) @(negedge clk);
        read_status = 1;
        @(negedge clk);
        read_status = 0;
        if (!rvalid || status[2:1] !== 2'b01 || accepted-before_count != 25)
            $fatal(1, "missing commit or config word");
    endtask

    task automatic packet_check(input bit [63:0] expected, input integer first);
        integer i, cycles;
        i = 0;
        cycles = 0;
        while (i < 258) begin
            @(negedge clk);
            ready = cycles%5 != 2;
            cycles++;
            @(posedge clk);
            if (valid && ready) begin
                if (last !== (i == 257)) $fatal(1, "bad TLAST %0d", i);
                if (packet !== ((i == 0 || i == 257) ? first : expected))
                    $fatal(1, "stale data or index %0d %h", i, packet);
                i++;
            end
        end
        @(negedge clk);
        ready = 0;
    endtask

    initial begin
        repeat (20) @(negedge clk);
        rst_n = 1;
        store(6'h28, 1);
        configure(16'h2000,16'hc000);
        store(6'h2c, 16'h8000);
        repeat (500) @(negedge clk);
        packet_check(64'hc000000020000000, 1);
        // 留下尚未消费的旧样本，停机，交换偏置，编号必须从 1 重新开始。
        repeat (200) @(negedge clk);
        if (!present || !busy) $fatal(1, "no queued data before stop");
        store(6'h2c, 0);
        repeat (16) @(negedge clk);
        if (valid || fifo_n) $fatal(1, "stop failed");
        configure(16'hc000,16'h2000);
        store(6'h2c, 16'h8000);
        packet_check(64'h20000000c0000000, 1);
        packet_check(64'h20000000c0000000, 257);
        if (!busy) $fatal(1, "unexpected overflow");
        $display("UNIFIED_CAPTURE_PASS config_words=%0d packets=3", accepted);
        $finish;
    end
    initial begin #200000; $fatal(1, "timeout"); end
endmodule
