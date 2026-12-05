// Self-checking board adapter: 14-bit offset binary in, 16-bit offset binary
// out, and a registered model with crossed input lanes and controllable faults.
`timescale 1ns/1ps
module tb_fabric_io;
    bit clk=0,rst=0,locked=1,send=0,adc_valid=1,ready=1;
    always #5 clk=!clk;
    logic [31:0] cfg=0;
    logic [15:0] gate=0;
    logic [1:0] clip=0;
    wire [1:0] enables,over;
    wire [3:0] fault;
    wire [63:0] tx,rx,record;
    wire tx_valid,rx_valid,rx_ready,clock_ok,tx_ready,valid,busy,cfg_ready;
    wire [15:0] da,db;
    wire [31:0] x,y;
    logic [13:0] a,b;
    always @(posedge clk) begin
        a<=db[15:2]; b<=da[15:2];
    end
    bx71_parallel_codec #(.ADC_BITS(14),.DAC_BITS(16)) phy(
        .clk(clk),.rst_n(rst),.locked(locked),.dac_enable(enables),
        .adc1(a),.adc2(b),.adc_valid(adc_valid),.adc_clip(clip),.dac1(da),.dac2(db),
        .link_ready(clock_ok),.adc_overrange(over),.m_axis_adc_tdata(rx),
        .m_axis_adc_tvalid(rx_valid),.m_axis_adc_tready(rx_ready),
        .s_axis_dac_tdata(tx),.s_axis_dac_tvalid(tx_valid && ready),.s_axis_dac_tready(tx_ready));
    bit wr=0;
    bit [17:0] address;
    bit [31:0] word_in;
    task automatic regwrite(input integer i,input logic [31:0] data);
        @(negedge clk);address=i*4;word_in=data;wr=1;
        @(negedge clk);wr=0;repeat(3) @(negedge clk);
    endtask
    task automatic sweep(input bit second);
        integer n;
        gate=0;repeat(16)@(negedge clk);
        regwrite(2,512);regwrite(3,second?388:132);
        regwrite(6,1);regwrite(7,0);regwrite(8,32'h04000000);regwrite(9,32'h40000000);
        gate=16'h8080;repeat(150)@(negedge clk);
        regwrite(1,1);n=0;
        while(!dut.done && !dut.error) begin
            @(negedge clk);
            if(dut.busy && dut.left!=0 && enables!==(second?2:1))$fatal(1,"wrong gate");
            if(valid)begin
                if(second ? record[63:32]!==0 : record[31:0]!==0)$fatal(1,"inactive crossed ADC not silent");
                if(record!==0)n++;
            end
        end
        if(n<400 || dut.error || enables)$fatal(1,"sweep result or mute");
        gate=0;repeat(16)@(negedge clk);
    endtask
    assign x=dut.nco1;assign y=dut.nco2;
    bx71_fabric_io dut(.s_axi_aclk(clk),.s_axi_aresetn(rst),
        .s_axi_awaddr(address),.s_axi_wdata(word_in),.s_axi_wstrb(4'hf),.s_axi_awvalid(wr),.s_axi_wvalid(wr),.s_axi_arvalid(1'b0),.s_axi_bready(1'b1),.s_axi_rready(1'b1),
        .s_axis_feed_tvalid(1'b0),.link_ready(clock_ok),.adc_overrange(over),
        .s_axis_adc_tdata(rx),.s_axis_adc_tvalid(rx_valid),.s_axis_adc_tready(rx_ready),
        .m_axis_dac_tdata(tx),.m_axis_dac_tvalid(tx_valid),.m_axis_dac_tready(tx_ready && ready),
        .dac_enable(enables),.link_fault(fault),.s_axis_cfg_tdata(cfg),.s_axis_cfg_tvalid(send),
        .s_axis_cfg_tready(cfg_ready),.sample_div(32'd1),.cap_len(gate),
        .m_axis_cap_tdata(record),.m_axis_cap_tvalid(valid),.m_axis_cap_tready(1'b1),.cap_busy(busy));
    task automatic write_cfg(input integer idx,input integer v);
        @(negedge clk);cfg={8'ha5,idx[7:0],v[15:0]};send=1;
        @(negedge clk);send=0;
    endtask
    task automatic arm;
        gate=0;repeat(16) @(negedge clk);gate=16'h8000;
        repeat(180) @(negedge clk);
        // 半带滤波与成对锁存增加了流水延迟，允许两个输出拍，仍必须看到有效数据。
        for (int wait_cycles=0; wait_cycles<4 && valid!==1'b1; wait_cycles++) @(negedge clk);
        if(!busy || !valid) $fatal(1,"not armed busy=%b valid=%b run=%b half=%b strobe=%b monitor=%b guard=%b phy=%b overflow=%b",busy,valid,dut.running,dut.half,dut.monitor_strobe,dut.monitor,dut.guard_filter,dut.physical,dut.overflow);
    endtask
    // 用独立的直接卷积核对物理 ADC。第 11 拍取最近样本，另外 30 拍为滤波历史。
    integer coeff[0:30]='{-5,0,54,0,-210,0,581,0,-1335,0,2801,0,-6039,0,20537,
                         32768,20537,0,-6039,0,2801,0,-1335,0,581,0,-210,0,54,0,-5};
    reg [63:0] raw_history[0:41];
    always @(posedge clk) begin
        raw_history[0]<=rx;
        for (int k=1;k<42;k++) raw_history[k]<=raw_history[k-1];
    end
    function automatic signed [31:0] filtered(input integer lane);
        longint signed z;
        z=0;
        for(int j=0;j<31;j++) z+=longint'($signed(raw_history[11+j][lane*32+:32]))*coeff[j];
        filtered=(z+(z<0 ? 32767 : 32768))>>>16;
    endfunction
    reg [63:0] held;
    integer checked=0;
    initial begin
        repeat(6) @(negedge clk);rst=1;
        // +0.25 and -0.5 constant offsets with zero excitation.
        write_cfg(7,16'h2000);write_cfg(19,16'hc000);
        write_cfg(10,4);write_cfg(22,4);write_cfg(255,3);
        arm();
        if(enables!==0 || da!==16'h8000 || db!==16'h8000 || record!==64'hc000000020000000)
            $fatal(1,"self test leaked into DAC or wrong source");
        gate=0;write_cfg(10,12);write_cfg(255,0);arm();
        if(enables!==3 || da!==16'ha000 || db!==16'h4000 || record!==64'h20000000c0000000)
            $fatal(1,"adapter lane order or coding %h %h %h",da,db,record);
        // Different-phase data verifies the model latency and sign on both lanes.
        gate=0;write_cfg(7,0);write_cfg(19,0);write_cfg(3,16'h1000);write_cfg(15,16'h0800);
        write_cfg(5,16'h5000);write_cfg(17,16'h3000);write_cfg(255,3);arm();
        repeat(128) begin
            if (rx[17:0]!==0 || rx[49:32]!==0) $fatal(1,"ADC coding");
            if (valid && record!=={filtered(1),filtered(0)})
                $fatal(1,"filtered ADC pair %h expected %h",record,{filtered(1),filtered(0)});
            if(valid && record[31]!=record[63]) checked++;
            @(negedge clk);
        end
        if(checked<20) $fatal(1,"no lane diversity");
        sweep(0);sweep(1);arm();
        $display("ROUTING_IO_PASS: OUT1/OUT2 independently gated and sampled by crossed ADCs");
        adc_valid=0;repeat(4) @(negedge clk);adc_valid=1;repeat(8) @(negedge clk);
        if(!fault[2] || busy || valid) $fatal(1,"missing sample not latched");
        arm(); clip=2;repeat(4) @(negedge clk);clip=0;
        if(!fault[1] || busy) $fatal(1,"overrange ignored");
        arm(); locked=0;repeat(4) @(negedge clk);
        if(busy || enables || da!==16'h8000 || db!==16'h8000) $fatal(1,"clock loss");
        locked=1;arm();ready=0;held=tx;repeat(5) @(negedge clk);
        if(!fault[3] || busy || enables || tx!==held || !tx_valid) $fatal(1,"DAC stall not fail closed");
        ready=1;gate=0;write_cfg(10,4);write_cfg(255,0);arm();
        if(fault || enables || record!=={dut.monitor_y,dut.monitor_x}) $fatal(1,"return to self test");
        $display("CONVERTER_PASS ADC14 DAC16 crossed lanes / mute / clock loss / missing pair / overrange / stall / recovery");
        $finish;
    end
endmodule
