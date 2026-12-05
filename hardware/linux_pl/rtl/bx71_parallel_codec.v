// Example device boundary for synchronous parallel converters. The board
// wrapper owns clock forwarding, pin timing, deskew and converter SPI init.
// ADC/DAC words are right-justified. Both lanes use one shared sample clock.
module bx71_parallel_codec #(
    parameter integer ADC_BITS=16, DAC_BITS=16,
    parameter integer ADC_OFFSET_BINARY=1, DAC_OFFSET_BINARY=1
)(
    (* X_INTERFACE_INFO="xilinx.com:signal:clock:1.0 clk CLK" *)
    (* X_INTERFACE_PARAMETER="ASSOCIATED_BUSIF m_axis_adc:s_axis_dac, ASSOCIATED_RESET rst_n" *)
    input wire clk,
    (* X_INTERFACE_INFO="xilinx.com:signal:reset:1.0 rst_n RST" *)
    (* X_INTERFACE_PARAMETER="POLARITY ACTIVE_LOW" *)
    input wire rst_n,
    input wire locked, input wire [1:0] dac_enable,
    input wire [ADC_BITS-1:0] adc1,adc2,
    input wire adc_valid, input wire [1:0] adc_clip,
    output reg [DAC_BITS-1:0] dac1,dac2,
    output wire link_ready, output reg [1:0] adc_overrange,
    output reg [63:0] m_axis_adc_tdata, output reg m_axis_adc_tvalid,
    input wire m_axis_adc_tready,
    input wire [63:0] s_axis_dac_tdata, input wire s_axis_dac_tvalid,
    output wire s_axis_dac_tready
);
    localparam [ADC_BITS-1:0] ADC_MASK=ADC_OFFSET_BINARY ? (1 << (ADC_BITS-1)) : 0;
    localparam [DAC_BITS-1:0] DAC_MASK=DAC_OFFSET_BINARY ? (1 << (DAC_BITS-1)) : 0;
    localparam integer SHIFT=32-DAC_BITS;
    localparam signed [33:0] MAXIMUM=(34'sd1 << (DAC_BITS-1))-1;
    localparam signed [33:0] HALF=(34'sd1 << SHIFT) >> 1;
    function [DAC_BITS-1:0] quantize;
        input signed [31:0] sample;
        reg signed [33:0] wide;
        begin
            wide=sample;
            if(SHIFT!=0) wide=(wide+HALF-(wide<0?34'sd1:34'sd0)) >>> SHIFT;
            if(wide>MAXIMUM) wide=MAXIMUM;
            quantize=wide[DAC_BITS-1:0]^DAC_MASK;
        end
    endfunction
    reg lost;
    assign link_ready=rst_n && locked && !lost;
    assign s_axis_dac_tready=1;
    always @(posedge clk) begin
        if (!rst_n) begin
            m_axis_adc_tvalid<=0; m_axis_adc_tdata<=0; adc_overrange<=0; lost<=0;
        end else if(!m_axis_adc_tvalid || m_axis_adc_tready) begin
            m_axis_adc_tvalid<=adc_valid && link_ready;
            m_axis_adc_tdata<={adc2^ADC_MASK,{(32-ADC_BITS){1'b0}},adc1^ADC_MASK,{(32-ADC_BITS){1'b0}}};
            adc_overrange<=adc_clip;
        end else if(adc_valid) lost<=1; // an ADC cannot stop while its sink stalls
        dac1<=link_ready && dac_enable[0] && s_axis_dac_tvalid ? quantize(s_axis_dac_tdata[31:0]) : DAC_MASK;
        dac2<=link_ready && dac_enable[1] && s_axis_dac_tvalid ? quantize(s_axis_dac_tdata[63:32]) : DAC_MASK;
    end
endmodule
