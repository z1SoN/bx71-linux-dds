`timescale 1ns/1ps
module tb_fabric;
    bit clk=0,rst=0,wr=0,feed=0,fin=0,ready=1;
    always #5 clk=!clk;
    bit [17:0] address;
    bit [31:0] word_in;
    bit [63:0] pcm;
    bit [15:0] gate=0;
    wire [63:0] pair;
    wire valid,busy,accept;
    // 验证空闲时禁止接收任意波，装载阶段不能丢失第一拍或 TLAST。
    bx71_fabric dut(.s_axi_aclk(clk),.s_axi_aresetn(rst),
      .s_axi_awaddr(address),.s_axi_awvalid(wr),.s_axi_wdata(word_in),.s_axi_wstrb(4'hf),.s_axi_wvalid(wr),.s_axi_bready(1'b1),
      .s_axi_arvalid(1'b0),.s_axi_araddr(18'd0),.s_axi_rready(1'b1),
      .s_axis_cfg_tdata(0),.s_axis_cfg_tvalid(1'b0),.cap_len(gate),.sample_div(1),
      .s_axis_feed_tdata(pcm),.s_axis_feed_tvalid(feed),.s_axis_feed_tlast(fin),.s_axis_feed_tready(accept),
      .m_axis_cap_tdata(pair),.m_axis_cap_tvalid(valid),.m_axis_cap_tready(ready),.cap_busy(busy));
    task automatic regwrite(input integer i,input logic [31:0] data);
        @(negedge clk);address=i*4;word_in=data;wr=1;
        @(negedge clk);wr=0;repeat(3) @(negedge clk);
    endtask
    reg signed [31:0] hist[0:7];
    integer i,k,kind,n,divisor;
    logic signed [31:0] exp_x,exp_y;
    logic [31:0] prbs;
    logic signed [95:0] xx,yy,iq;
    real err;
    task automatic job(input integer mode,input integer len,input integer div);
      begin
        kind=mode;n=len;divisor=div;
        gate=0;regwrite(1,2);regwrite(2,n);regwrite(3,mode);regwrite(6,div);
        regwrite(7,0);regwrite(8,32'h04000000);regwrite(9,32'h40000000);regwrite(10,32);
        if(!(mode&5)) begin
            regwrite(1,4);
            for(i=0;i<(mode==24?n:(n+1)/2);i++) begin
                @(negedge clk);feed=1;fin=(i==(mode==24?n:(n+1)/2)-1);
                if(mode==24) pcm={32'hff000000-i,32'h10000000+i};
                else pcm={32'h10000001+32'd2*i,32'h10000000+32'd2*i};
                if(!accept)$fatal(1,"preload");
            end
            @(negedge clk);feed=0;fin=0;
        end
        gate=16'h8080;repeat(150)@(negedge clk);
        if(!busy)$fatal(1,"not armed");
        k=0;xx=0;yy=0;prbs=1;iq=0;
        regwrite(1,1);
        while(!dut.done && !dut.error) begin
            @(negedge clk);
            if(mode&128 && ((mode&256)?(dut.drive1!==0):(dut.drive2!==0))) $fatal(1,"unselected output active");
            if(valid) begin
                if(k<n) begin
                    exp_x=pair[31:0];exp_y=pair[63:32];
                    if(^pair===1'bx)$fatal(1,"X on capture");
                    if(mode&512) begin
                        if(mode&256) begin
                            if(exp_y!==((32'h10000000+k)>>1) || exp_x!==(k<8?0:((32'h10000000+k-8)>>4)))$fatal(1,"OUT2 fixture");
                        end else if(exp_x!==32'h10000000+k || exp_y!==(k<8?0:((32'h10000000+k-8)>>3)))$fatal(1,"OUT1 fixture");
                    end else if(mode&1) begin
                        if(exp_x!==(prbs[0]?32'h40000000:32'hc0000000))$fatal(1,"PRBS");
                        prbs=(prbs>>1)^(prbs[0]?32'h80200003:0);
                    end else if(!(mode&4)) begin
                        if(exp_x!==32'h10000000+k)$fatal(1,"AWG %d %h",k,exp_x);
                        if(mode==24 && exp_y!==32'hff000000-k)$fatal(1,"stereo order");
                    end
                    if(mode&2) begin
                        if(k<8 && exp_y!==0)$fatal(1,"history");
                        if(k>=8 && exp_y!==($signed(hist[k%8])>>>1))$fatal(1,"delay at %d",k);
                    end
                    hist[k%8]=exp_x;
                    xx=xx+exp_x*exp_x;yy=yy+exp_y*exp_y;
                end else if(pair!==0)$fatal(1,"bad padding");
                k++;
            end
        end
        if(dut.error || k!=((n+255)/256)*256 || dut.pos!=n || dut.xx!==xx || dut.yy!==yy)
            $fatal(1,"count/sums %d %d %h %h",k,dut.pos,xx,dut.xx);
        if(dut.last_time-dut.first_time!=(n-1)*div)$fatal(1,"time base");
        if(mode==6 && (dut.xi!==xx || dut.xq>96'sd10000000000000 || dut.xq< -96'sd10000000000000))
            $fatal(1,"IQ error");
        $display("CAP_PASS mode=%d n=%d divisor=%d",mode,n,div);
      end
    endtask
    initial begin
        repeat(6) @(negedge clk);rst=1;
        if (accept) $fatal(1,"AWG consumed a word before LOAD");
        job(2,9632,1);job(24,601,5);job(3,16384,1);job(6,4096,1);job(4,1024,37);
        regwrite(1,1);repeat(80) @(negedge clk);regwrite(1,2);
        if(dut.busy || dut.done)$fatal(1,"abort failed");
        job(3,257,2);job(640,513,1);job(896,513,3);
        $display("FABRIC_PASS");$finish;
    end
    initial begin #6000000; $fatal(1,"timeout");end
endmodule
