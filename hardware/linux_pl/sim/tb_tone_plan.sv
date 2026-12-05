// 扫频顶层测试。按 AXI-Lite 地址下发任务，独立累加每一对输入与参考并逐字检查回读。
// 覆盖 32 点批次、分频空拍、不同通道的分窗边界、清零和非法长度。
`timescale 1ns/1ps
module tb_tone_plan;
    bit clk=0,rst=0,wr=0,rd=0;
    always #5 clk=!clk;
    bit [17:0] addr;
    bit [31:0] value;
    bit [15:0] gate;
    wire [31:0] out;
    wire valid,raw;
    bx71_fabric dut(
        .s_axi_aclk(clk),.s_axi_aresetn(rst),.s_axi_awaddr(addr),.s_axi_awvalid(wr),
        .s_axi_wdata(value),.s_axi_wstrb(4'hf),.s_axi_wvalid(wr),.s_axi_bready(1'b1),
        .s_axi_araddr(addr),.s_axi_arvalid(rd),.s_axi_rdata(out),.s_axi_rvalid(valid),.s_axi_rready(1'b1),
        .s_axis_cfg_tdata(0),.s_axis_cfg_tvalid(1'b0),.cap_len(gate),.sample_div(1),
        .s_axis_feed_tdata(64'b0),.s_axis_feed_tvalid(1'b0),.s_axis_feed_tlast(1'b0),
        .m_axis_cap_tvalid(raw),.m_axis_cap_tready(1'b1));
    task automatic write(input integer k,input logic[31:0] d);
        @(negedge clk);addr=k*4;value=d;wr=1;
        @(negedge clk);wr=0;repeat(3)@(negedge clk);
    endtask
    task automatic read(input integer k,output logic[31:0] d);
        @(negedge clk);addr=k*4;rd=1;
        @(negedge clk);rd=0;if(!valid)$fatal(1,"read failed");d=out;
    endtask
    integer id=-1,seen=0;
    logic signed [95:0] ai,aq,bi,bq,ax,by;
    logic [255:0] expected[0:31][0:3];
    logic [95:0] full_x[0:31],full_y[0:31];
    logic [63:0] t0[0:31],t1[0:31];
    always @(posedge clk)begin
        if(raw)$fatal(1,"Unexpected DMA payload in statistics mode");
        if(dut.fire)begin id=id+1;seen=0;ai=0;aq=0;bi=0;bq=0;ax=0;by=0;end
        if(dut.sample)begin
            ai=ai+$signed(dut.input_a)*$signed(dut.nco1); aq=aq+$signed(dut.input_a)*$signed(dut.nco2);
            bi=bi+$signed(dut.response)*$signed(dut.nco1); bq=bq+$signed(dut.response)*$signed(dut.nco2);
            ax=ax+$signed(dut.input_a);by=by+$signed(dut.response);
            seen=seen+1;
            if(seen==1)t0[id]=dut.cycles;
            if(seen==85)expected[id][0]={ax[63:0],aq,ai};
            if(seen==171)expected[id][1]={ax[63:0],aq,ai};
            if(seen==91)expected[id][2]={by[63:0],bq,bi};
            if(seen==174)expected[id][3]={by[63:0],bq,bi};
            if(seen==257)begin full_x[id]=ai;full_y[id]=bq;t1[id]=dut.cycles;end
        end
    end
    integer n,j,k,offset;
    logic [31:0] word;
    logic [255:0] got;
    initial begin
        repeat(8)@(negedge clk);rst=1;gate=16'h8080;
        repeat(140)@(negedge clk);
        write(2,257);write(3,2048+512+128+4);write(6,3);write(9,32'h40000000);write(10,50);
        write(46,(171<<16)+85);write(47,(174<<16)+91);
        write(192,33);read(192,word);if(!word[9])$fatal(1,"Missing invalid length error");
        write(1,2);
        for(n=0;n<32;n=n+1)begin write(128+n*2,n*433);write(129+n*2,32'h01234567+n*2000000);end
        write(192,32);repeat(37000)@(negedge clk);
        read(192,word);
        if(word!==32'h420 || id!=31)$fatal(1,"batch status %h id %d",word,id);
        for(n=0;n<32;n=n+1)begin
            offset=1024+n*64;
            for(j=0;j<4;j=j+1)begin
                for(k=0;k<8;k=k+1)read(offset+32+j*8+k,got[k*32+:32]);
                if(got!==expected[n][j])$fatal(1,"cut %d/%d got %h expected %h",n,j,got,expected[n][j]);
            end
            for(k=0;k<3;k=k+1)read(offset+6+k,got[k*32+:32]);
            if(got[95:0]!==full_x[n])$fatal(1,"X/I total");
            for(k=0;k<3;k=k+1)read(offset+15+k,got[k*32+:32]);
            if(got[95:0]!==full_y[n])$fatal(1,"Y/Q total");
            for(k=0;k<4;k=k+1)read(offset+24+k,got[k*32+:32]);
            if(got[127:0]!=={t1[n],t0[n]} || t1[n]-t0[n]!=768)$fatal(1,"ticks");
            read(offset+31,word);if(word!=257)$fatal(1,"length");
        end
        $display("TONE_PLAN_PASS records=%0d",id+1);
        $finish;
    end
    initial begin #600000;$fatal(1,"simulation timeout");end
endmodule
