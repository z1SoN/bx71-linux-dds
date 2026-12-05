`ifdef BX71_SEQUENCE_BUS
    // Buffer AW/W independently so both arrival orders and response stalls work.
    reg aw_saved, w_saved;
    reg [17:0] write_addr;
    reg [31:0] write_data;
    reg [3:0] write_strb;
    wire commit = aw_saved && w_saved;
    assign s_axi_awready = s_axi_aresetn && !aw_saved && !s_axi_bvalid;
    assign s_axi_wready = s_axi_aresetn && !w_saved && !s_axi_bvalid;
    assign s_axi_bresp = 2'b00;
    always @(posedge s_axi_aclk) begin
        if (!s_axi_aresetn) begin
            aw_saved <= 0;
            w_saved <= 0;
            s_axi_bvalid <= 0;
        end else begin
            if (s_axi_awready && s_axi_awvalid) begin
                aw_saved <= 1;
                write_addr <= s_axi_awaddr;
            end
            if (s_axi_wready && s_axi_wvalid) begin
                w_saved <= 1;
                write_data <= s_axi_wdata;
                write_strb <= s_axi_wstrb;
            end
            if (commit) begin
                aw_saved <= 0;
                w_saved <= 0;
                s_axi_bvalid <= 1;
            end else if (s_axi_bready) s_axi_bvalid <= 0;
        end
    end

`endif
