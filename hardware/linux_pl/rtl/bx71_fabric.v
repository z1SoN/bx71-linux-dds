// Monitor and triggered jobs share the same pair of NCOs, physical
// boundary, sample counter, packetizer and SG DMA. Nothing is clocked by a
// programmable divider: a tick selects the actual measurement sample.
`include "bx71_stream.vh"
`include "bx71_nco32.vh"
`ifdef BX71_CONVERTER_IO
module bx71_fabric_io(
    input wire [63:0] s_axis_adc_tdata,input wire s_axis_adc_tvalid,output wire s_axis_adc_tready,
    output wire [63:0] m_axis_dac_tdata,output wire m_axis_dac_tvalid,input wire m_axis_dac_tready,
    input wire link_ready,input wire [1:0] adc_overrange,output wire [1:0] dac_enable,output wire [3:0] link_fault,
    (* X_INTERFACE_PARAMETER="FREQ_HZ 100000000, ASSOCIATED_BUSIF s_axi:s_axis_cfg:s_axis_feed:m_axis_cap:s_axis_adc:m_axis_dac, ASSOCIATED_RESET s_axi_aresetn" *)
`else
module bx71_fabric(
    (* X_INTERFACE_PARAMETER="FREQ_HZ 100000000, ASSOCIATED_BUSIF s_axi:s_axis_cfg:s_axis_feed:m_axis_cap, ASSOCIATED_RESET s_axi_aresetn" *)
`endif
    (* X_INTERFACE_INFO="xilinx.com:signal:clock:1.0 s_axi_aclk CLK" *)
    input wire s_axi_aclk,
    (* X_INTERFACE_INFO="xilinx.com:signal:reset:1.0 s_axi_aresetn RST" *)
    (* X_INTERFACE_PARAMETER="POLARITY ACTIVE_LOW" *)
    input wire s_axi_aresetn,
    input wire [17:0] s_axi_awaddr,input wire s_axi_awvalid,output wire s_axi_awready,
    input wire [31:0] s_axi_wdata,input wire [3:0] s_axi_wstrb,input wire s_axi_wvalid,output wire s_axi_wready,
    output wire [1:0] s_axi_bresp,output reg s_axi_bvalid,input wire s_axi_bready,
    input wire [17:0] s_axi_araddr,input wire s_axi_arvalid,output wire s_axi_arready,
    output wire [31:0] s_axi_rdata,output wire [1:0] s_axi_rresp,output reg s_axi_rvalid,input wire s_axi_rready,
    input wire [31:0] s_axis_cfg_tdata,input wire s_axis_cfg_tvalid,output wire s_axis_cfg_tready,
    input wire [63:0] s_axis_feed_tdata,input wire s_axis_feed_tvalid,input wire s_axis_feed_tlast,output wire s_axis_feed_tready,
    input wire [31:0] sample_div,input wire [15:0] cap_len,
    output wire [63:0] m_axis_cap_tdata,output wire m_axis_cap_tvalid,input wire m_axis_cap_tready,
    output reg cap_busy,output wire fifo_reset_n,output reg cap_done_tog
);
    `define BX71_SEQUENCE_BUS
    `include "sequence_bus.vh"
    `undef BX71_SEQUENCE_BUS
    wire clk=s_axi_aclk, rst_n=s_axi_aresetn;
    wire enable=cap_len[15], finite=cap_len[7];
    reg [6:0] wait_reset;
    wire running=&wait_reset;
    assign fifo_reset_n=rst_n && enable;
    always @(posedge clk)
        if(!rst_n || !enable) wait_reset<=0;
        else if(!running) wait_reset<=wait_reset+1;
    reg [383:0] shadow;
    reg [191:0] cfg1,cfg2;
    wire [7:0] index=s_axis_cfg_tdata[23:16];
    wire stage=s_axis_cfg_tvalid && s_axis_cfg_tready && s_axis_cfg_tdata[31:24]==8'ha5;
    wire apply=stage && index==255;
    assign s_axis_cfg_tready=rst_n;
    always @(posedge clk) begin
        if(!rst_n) begin shadow<=0;cfg1<=0;cfg2<=0;cap_done_tog<=0;end
        else if(apply) begin
            cfg1<=shadow[191:0];cfg2<=shadow[383:192];cap_done_tog<=!cap_done_tog;
        end else if(stage && index<24) shadow[index[4:0]*16+:16]<=s_axis_cfg_tdata[15:0];
    end
    wire [15:0] wr=write_addr[17:2];
    wire command=commit && wr==1 && write_strb[0];
    wire abort_job=command && write_data[1];
    reg [31:0] count,divisor,seed,settle,gain;
    reg [63:0] step,cycles,first_time,last_time;
    reg [11:0] mode;
    reg [31:0] cut_x,cut_y;
    // 独立的分窗积分任务不占用采集 DMA。
    wire stats_only=mode[11] && mode[2] && finite;
    reg busy,done,error,loading,armed;
    reg [14:0] loaded;
    reg [31:0] left,ticks,delay_count,lfsr;
    reg [7:0] padding;
    reg [3:0] drain;
    reg [14:0] pos;
    reg [31:0] history[0:7];
    integer k;
    // bit 0 PRBS, 1 delay8/2, 2 step NCO, 3 stereo AWG,
    // 4 independent output pair, 5 capture live generators, 6 wait for rising X.
    wire awg=!(mode[0] || mode[2] || mode[5]);
    wire batch,issue,saving;
    wire [63:0] plan_step;
    wire [31:0] plan_status,plan_data;
    wire [4:0] plan_field;
    wire start=((command && write_data[0] && !batch) || issue) && !busy && !loading && finite && running;
    wire legal=count!=0 && count<=16384 && divisor!=0 &&
        (!awg || (mode[3] ? count<=loaded : count<=2*loaded));
    wire fire=start && legal;
    always @(posedge clk) begin
        if(!rst_n) begin mode<=0;count<=0;divisor<=1;seed<=1;gain<=32'h40000000;settle<=0;step<=0;cycles<=0;end
        else begin
            cycles<=cycles+1;
            if(commit && !busy && !batch && &write_strb) case(wr)
                2: count<=write_data;
                3: mode<=write_data[11:0];
                46: cut_x<=write_data;
                47: cut_y<=write_data;
                5: seed<=write_data;
                6: divisor<=write_data;
                7: step[31:0]<=write_data;
                8: step[63:32]<=write_data;
                9: gain<=write_data;
                10: settle<=write_data;
            endcase
        end
    end
    (* ram_style="block" *) reg [63:0] table_ram[0:8191];
    reg [63:0] next_pair;
    // 仅在 LOAD 到 TLAST 之间接收任意波，避免未启动时吞掉首拍。
    assign s_axis_feed_tready=loading && loaded<8192;
    wire load=loading && s_axis_feed_tready && s_axis_feed_tvalid;
    always @(posedge clk) begin
        if(!rst_n || abort_job) loading<=0;
        else if(command && write_data[2] && !busy) loading<=1;
        else if(load && s_axis_feed_tlast) loading<=0;
        if(!rst_n || (command && write_data[2] && !busy)) loaded<=0;
        else if(load) loaded<=loaded+1;
        if(load) table_ram[loaded[12:0]]<=s_axis_feed_tdata;
    end
    wire [63:0] tone_step=batch ? plan_step : step;
    wire [191:0] tone1={32'd4,32'd0,32'd0,gain,tone_step};
    wire [191:0] tone2={32'd4,32'h40000000,32'd0,gain,tone_step};
    wire use_tone=finite && mode[2];
    wire [31:0] nco1,nco2;
    bx71_nco32 source1(clk,rst_n,(apply && s_axis_cfg_tdata[0]) || (fire && mode[2]),use_tone?tone1:cfg1,nco1);
    bx71_nco32 #(.SEED_A(64'h9e3779b97f4a7c15), .SEED_B(64'hbf58476d1ce4e5b9)) source2(clk,rst_n,(apply && s_axis_cfg_tdata[1]) || (fire && mode[2]),use_tone?tone2:cfg2,nco2);
    wire [31:0] xsrc=mode[0] ? (lfsr[0] ? 32'h40000000 : 32'hc0000000) :
        awg ? (!mode[3] && pos[0] ? next_pair[63:32] : next_pair[31:0]) : nco1;
    wire [31:0] ysrc=mode[3] ? next_pair[63:32] : mode[5] ? nco2 : xsrc;
    // Finite sweep: bit 7 owns the output gates, 8 selects OUT2,
    // 9 inserts the asymmetric digital fixture, 10 selects the live trigger lane.
    wire routed=finite && mode[7] && !mode[5];
    wire second_out=routed && mode[8];
    wire [31:0] drive1=second_out ? 0 : finite && !mode[5] ? (busy && left!=0 ? xsrc : 0) : nco1;
    wire [31:0] drive2=(routed && !mode[8]) ? 0 : finite && !mode[5] ? (busy && left!=0 ? ysrc : 0) : nco2;
    wire [31:0] x,y;
    wire link_ok;
`ifdef BX71_CONVERTER_IO
    wire physical=cfg1[163];
    reg [3:0] fault;
    reg [63:0] tx;
    reg txvalid;
    assign link_fault=fault;
    assign s_axis_adc_tready=rst_n;
    assign m_axis_dac_tvalid=txvalid;
    assign m_axis_dac_tdata=tx;
    wire allow=physical && link_ready && !fault[3];
    assign dac_enable=(routed ? (busy && left!=0 ? (mode[8]?2'b10:2'b01) : 2'b00)
                               : {cfg2[162],cfg1[162]}) & {2{allow}};
    always @(posedge clk) begin
        if(!rst_n) begin tx<=0;txvalid<=0;end
        else if(!txvalid || m_axis_dac_tready) begin txvalid<=allow;tx<=allow?{drive2,drive1}:0;end
        if(!rst_n || !physical) fault<=0;
        else begin
            if(txvalid && !m_axis_dac_tready) fault[3]<=1;
            if(!running) fault[2:0]<=0;
            else begin
                if(!link_ready || !s_axis_adc_tvalid) fault[2]<=1;
                fault[1:0]<=fault[1:0]|adc_overrange;
            end
        end
    end
    assign link_ok=!physical || (link_ready && s_axis_adc_tvalid && !(|fault) && !(|adc_overrange));
    assign x=physical?s_axis_adc_tdata[31:0]:drive1;
    assign y=physical?s_axis_adc_tdata[63:32]:drive2;
`else
    wire physical=0;
    assign x=drive1;assign y=drive2;assign link_ok=1;
`endif
    reg prior_sign;
    wire trig_sign=mode[10]?y[31]:x[31];
    wire edge_hit=armed && prior_sign && !trig_sign;
    wire sample=busy && left!=0 && delay_count==0 && ticks==0 && (!armed || edge_hit);
    wire [14:0] fetch_pos=pos+sample;
    always @(posedge clk) next_pair<=table_ram[mode[3]?fetch_pos[12:0]:fetch_pos[13:1]];
    // Test fixture is driven by the selected output bus, never by the expected result.
    wire [31:0] excitation=second_out?drive2:drive1;
    wire fixture=routed && mode[9] && !physical;
    wire [31:0] input_a=physical?x:fixture && second_out?
        {{4{history[7][31]}},history[7][31:4]}:excitation;
    wire [31:0] response=physical || mode[4] ? y :
        fixture ? (second_out ? {excitation[31],excitation[31:1]} :
                     {{3{history[7][31]}},history[7][31:3]}) :
        mode[1] ? {history[7][31],history[7][31:1]} : excitation;
    reg [31:0] first_i,first_q;
    always @(posedge clk) if(sample && pos==0) begin first_i<=nco1; first_q<=nco2; end
    reg [63:0] pair;
    reg pair_valid,overflow;
    reg half;
    always @(posedge clk) begin
        prior_sign<=trig_sign;
        half<=running && !half;
        pair_valid<=0;
        if(!rst_n || !enable || abort_job) begin
            busy<=0;done<=0;error<=0;pos<=0;left<=0;padding<=0;armed<=0;drain<=0;
        end else if(start) begin
            busy<=legal;done<=0;error<=!legal;pos<=0;left<=count;ticks<=0;
            delay_count<=settle+16;armed<=mode[6];lfsr<=seed==0?1:seed;
            padding<=0;drain<=0;
            for(k=0;k<8;k=k+1)history[k]<=0;
        end else if(busy) begin
            if(overflow || !link_ok) begin busy<=0;error<=1;end
            else if(delay_count!=0) delay_count<=delay_count-1;
            else if(sample) begin
                if(pos==0) first_time<=cycles;
                last_time<=cycles;
                pair<={response,input_a};pair_valid<=!stats_only;
                for(k=1;k<8;k=k+1) history[k]<=history[k-1];
                history[0]<=excitation;
                lfsr<=(lfsr>>1)^(lfsr[0]?32'h80200003:32'd0);
                left<=left-1;pos<=pos+1;armed<=0;ticks<=divisor-1;
                if(left==1) begin padding<=stats_only ? 0 : -count[7:0];drain<=10;end
            end else if(left!=0) begin
                if(ticks!=0)ticks<=ticks-1;
            end else if(padding!=0) begin
                pair<=0;pair_valid<=1;padding<=padding-1;
            end else if(drain!=0)drain<=drain-1;
            else begin busy<=0;done<=1;end
        end
    end
    // 只有连续监视按 half 限速。有限记录可每拍送一对，不能串行化。
    wire monitor = running && !finite;
    wire monitor_valid;
    wire [63:0] monitor_pair;
    // 实物 ADC 总在二抽一前限带。内部数字回环满速时保留逐码旁路，降速时也经过半带。
    wire guard_filter=(physical || sample_div[15:0]>1);
    wire [31:0] filtered_x,filtered_y;
    wire filtered_valid;
    wire [15:0] monitor_div=sample_div[15:0];
    wire precise_rate=monitor_div==2 || monitor_div==12 || monitor_div==125 || monitor_div==312 || monitor_div==625;
    bx71_halfband halfband(clk,monitor && link_ok && guard_filter,half,precise_rate,physical ? x : nco1,physical ? y : nco2,
                               filtered_x,filtered_y,filtered_valid);
    // 监视器只观察连续的 NCO 或物理输入。有限记录的 AWG 不能进入第一段 CIC 进位链。
    // 用同一拍寄存 X、Y 和有效位，不能改变两个通道的相对延时。
    reg [31:0] monitor_x,monitor_y;
    reg monitor_strobe;
    always @(posedge clk) begin
        monitor_strobe<=monitor && (guard_filter ? filtered_valid : half && link_ok);
        monitor_x<=guard_filter ? filtered_x : nco1;
        monitor_y<=guard_filter ? filtered_y : nco2;
    end
    wire [31:0] clip_count_x,clip_count_y;
    bx71_pair_decimator #(.PRECISION(1)) monitor_filter (
        .clk(clk), .run(monitor), .valid(monitor_strobe),
        .x(monitor_x),.y(monitor_y),
        .divisor(sample_div[15:0]), .reciprocal(sample_div[31:16]), .shift(cap_len[14:8]),
        .data(monitor_pair), .ready(monitor_valid),.clips_x(clip_count_x),.clips_y(clip_count_y)
    );
    wire push = finite ? pair_valid : monitor_valid;
    wire [63:0] payload = finite ? pair : monitor_pair;
    reg [63:0] held;
    reg stalled;
    always @(posedge clk) begin
        if(!running) begin stalled<=0;overflow<=0;end
        else if(!stalled && push && !m_axis_cap_tready) begin
            held<=payload;stalled<=1;overflow<=1;
        end else if(m_axis_cap_tready) stalled<=0;
        cap_busy<=running && !overflow && link_ok;
    end
    assign m_axis_cap_tvalid=running && (stalled || (push && !overflow));
    assign m_axis_cap_tdata=stalled?held:payload;
    wire signed [95:0] xx,yy,xi,xq,yi,yq,sx,sy;
    wire signed [31:0] xmin,xmax,ymin,ymax;
    // 把采样、参考和编号同时打一拍。切断 AWG RAM 到极值比较器的长路径。
    reg [31:0] ax,ay,ai,aq;
    reg [14:0] at_pos;
    reg metering;
    always @(posedge clk) begin
        ax<=input_a;ay<=response;ai<=nco1;aq<=nco2;at_pos<=pos;
        metering<=rst_n && !abort_job && sample;
    end
    bx71_integrator meter(clk,!rst_n || fire,metering,
                         ax,ay,ai,aq,
                         xx,yy,xi,xq,yi,yq,sx,sy,xmin,xmax,ymin,ymax);
    wire [31:0] window_data;
        bx71_tone_windows windows(clk,!rst_n || fire,metering,at_pos,cut_x,cut_y,
                                  xi,xq,yi,yq,sx,sy,saving ? plan_field : s_axi_araddr[6:2],window_data);
    assign s_axi_arready=rst_n && !s_axi_rvalid;
    assign s_axi_rresp=0;
    wire [895:0] stats={ymax,ymin,xmax,xmin,sy,sx,yq,yi,xq,xi,yy,xx};
    // 自动扫频使用独立的 32 点结果 RAM，读端在等待 AXI RREADY 时保持数据不动。
    wire [1023:0] plan_record={17'd0,pos,32'd0,first_q,first_i,last_time,first_time,stats[767:0]};
    wire read_beat=s_axi_arready && s_axi_arvalid;
    wire read_plan=s_axi_araddr[17:2]>=1024 && s_axi_araddr[17:2]<3072;
        bx71_tone_plan sequencer(clk,rst_n,abort_job,stats_only && running && !loading && legal,
            commit && &write_strb,wr,write_data,busy,done,error,batch,issue,plan_step,plan_status,
            plan_field,saving,plan_record[plan_field*32+:32],window_data,
            read_beat && read_plan,s_axi_araddr[12:2]-11'd1024,plan_data);
    reg select_plan;
    reg [31:0] control_read;
    assign s_axi_rdata=select_plan ? plan_data : control_read;
    always @(posedge clk) begin
        if(!rst_n) s_axi_rvalid<=0;
        else if(s_axi_arready && s_axi_arvalid) begin
            s_axi_rvalid<=1;select_plan<=read_plan;
            case(s_axi_araddr[17:2])
                192:control_read<=plan_status;
                0:control_read<=32'h42585246;
                2:control_read<=count;
                3:control_read<=mode;
                4:control_read<={26'd0,armed,loading,overflow,error,done,busy};
                5:control_read<=loaded;
                6:control_read<=divisor;
                11:control_read<=pos;
                12:control_read<=first_time[31:0];
                13:control_read<=first_time[63:32];
                14:control_read<=last_time[31:0];
                15:control_read<=last_time[63:32];
                44:control_read<=first_i;
                45:control_read<=first_q;
                46:control_read<=cut_x;
                47:control_read<=cut_y;
                48:control_read<=clip_count_x;
                49:control_read<=clip_count_y;
                default:control_read<=(s_axi_araddr[17:7]==2) ? window_data :
                                      stats[(s_axi_araddr[7:2]-16)*32+:32];
            endcase
        end else if(s_axi_rready) s_axi_rvalid<=0;
    end
endmodule
