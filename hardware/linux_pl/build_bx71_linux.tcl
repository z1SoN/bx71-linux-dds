# Vivado 2026.2 batch entry point for BX71-7020 Linux + HDMI + Streaming xfft + 1 MHz DDS Loopback.
# Usage:
#   vivado -mode batch -source hardware/linux_pl/build_bx71_linux.tcl -tclargs bd|bit ?output_dir?
#
# Official AMD/Xilinx IP Reuse:
#   - processing_system7 : FCLK_CLK0=100 MHz (AXI/DSP), FCLK_CLK1=50 MHz (DDS 1 MHz sampling clock)
#   - dds_compiler v6.0  : 32-bit programmable PINC, 16-bit Sine + 32-bit Phase output (SFDR > 90 dB)
#   - axis_data_fifo v2.0: Official async CDC FIFO (100M->50M DDS config, 50M->100M capture stream)
#   - axi_dma v7.1 (x2)  : Simple DMA for xfft (0x43C10000) & DDS loopback capture (0x43C50000)
#   - xfft v9.1          : Runtime-configurable 256..16384 float32 FFT (radix_4_burst_io)
#   - axi_vdma + v_tc + v_axi4s_vid_out + clk_wiz : Isolated HP1 720p60 HDMI display pipeline
#
# Address Map (PS M_AXI_GP0):
#   0x43C0_0000 : sweep_product (backward-compatible HLS double complex multiply)
#   0x43C1_0000 : axi_dma_fft   (AXI DMA for xfft, IRQ_F2P[0..1] = SPI 29, 30)
#   0x43C2_0000 : axi_vdma_hdmi (AXI VDMA MM2S -> HP1, IRQ_F2P[2] = SPI 31)
#   0x43C3_0000 : v_tc_hdmi     (Video Timing Controller, IRQ_F2P[3] = SPI 32)
#   0x43C4_0000 : bx71_pl_ctrl  (Magic/Caps + xfft cfg + DDS cfg + HDMI test pattern)
#   0x43C5_0000 : axi_dma_cap   (AXI DMA S2MM for 50 MSPS DDS loopback capture, IRQ_F2P[4] = SPI 33)

set here [file dirname [file normalize [info script]]]
set hw_root [file normalize [file join $here ..]]
set repo_root [file normalize [file join $hw_root ..]]

set mode [expr {[llength $argv] ? [lindex $argv 0] : {bd}}]
if {$mode ni {bd bit} || [llength $argv] > 2} {
    error "Usage: build_bx71_linux.tcl -tclargs bd|bit ?output_dir?"
}
set out [expr {[llength $argv] == 2 ? [file normalize [lindex $argv 1]] : [file join $hw_root build_bx71_linux]}]
set part xc7z020clg400-2
set ip_repo [file normalize [file join $repo_root hls sweep_product hls impl ip]]
if {![file isfile [file join $ip_repo component.xml]]} {
    error "Missing HLS IP at $ip_repo"
}

file mkdir $out
create_project -force bx71_linux $out -part $part
set_property ip_repo_paths [list $ip_repo] [current_project]
update_ip_catalog

add_files -norecurse [list \
    [file join $here rtl tmds_encoder.v] \
    [file join $here rtl rgb2dvi_tx.v] \
    [file join $here rtl bx71_pl_ctrl.v] \
    [file join $here rtl dds_wave_capture.v] \
]
add_files -fileset constrs_1 -norecurse [file join $here constraints bx71_v3_hdmi.xdc]
update_compile_order -fileset sources_1

create_bd_design bx71_linux_bd

# 1. Processing System 7: FCLK_CLK0 = 100 MHz (AXI/DSP), FCLK_CLK1 = 50 MHz (DDS Sampling Clock)
set ps [create_bd_cell -type ip -vlnv xilinx.com:ip:processing_system7:5.5 processing_system7_0]
source -notrace [file join $hw_root bx71_020_ps.tcl]
set_property -dict [concat $bx71_vendor_ps [list \
    CONFIG.PCW_USE_M_AXI_GP0 1 \
    CONFIG.PCW_USE_S_AXI_HP0 1 \
    CONFIG.PCW_S_AXI_HP0_DATA_WIDTH 64 \
    CONFIG.PCW_USE_S_AXI_HP1 1 \
    CONFIG.PCW_S_AXI_HP1_DATA_WIDTH 64 \
    CONFIG.PCW_USE_FABRIC_INTERRUPT 1 \
    CONFIG.PCW_IRQ_F2P_INTR 1 \
    CONFIG.PCW_FPGA_FCLK0_ENABLE 1 \
    CONFIG.PCW_EN_CLK0_PORT 1 \
    CONFIG.PCW_EN_RST0_PORT 1 \
    CONFIG.PCW_FPGA0_PERIPHERAL_FREQMHZ 100 \
    CONFIG.PCW_FPGA_FCLK1_ENABLE 1 \
    CONFIG.PCW_EN_CLK1_PORT 1 \
    CONFIG.PCW_FPGA1_PERIPHERAL_FREQMHZ 50 \
]] $ps

# 2. Clocks & Resets
set rst_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:proc_sys_reset:5.0 rst_axi]
set rst_dds [create_bd_cell -type ip -vlnv xilinx.com:ip:proc_sys_reset:5.0 rst_dds]
set clk_hdmi [create_bd_cell -type ip -vlnv xilinx.com:ip:clk_wiz:6.0 clk_wiz_hdmi]
set_property -dict [list \
    CONFIG.PRIM_IN_FREQ {100.000} \
    CONFIG.CLKOUT1_USED {true} \
    CONFIG.CLKOUT1_REQUESTED_OUT_FREQ {74.250} \
    CONFIG.CLKOUT2_USED {true} \
    CONFIG.CLKOUT2_REQUESTED_OUT_FREQ {371.250} \
    CONFIG.USE_LOCKED {true} \
    CONFIG.USE_RESET {true} \
    CONFIG.RESET_TYPE {ACTIVE_LOW} \
] $clk_hdmi
set rst_pix [create_bd_cell -type ip -vlnv xilinx.com:ip:proc_sys_reset:5.0 rst_pix]

set const_one [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconstant:1.1 const_one]
set_property -dict {CONFIG.CONST_WIDTH 1 CONFIG.CONST_VAL 1} $const_one
set const_zero16 [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconstant:1.1 const_zero16]
set_property -dict {CONFIG.CONST_WIDTH 16 CONFIG.CONST_VAL 0} $const_zero16
set const_zero1 [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconstant:1.1 const_zero1]
set_property -dict {CONFIG.CONST_WIDTH 1 CONFIG.CONST_VAL 0} $const_zero1

# 3. Unified PL Control Core (0x43C4_0000)
set pl_ctrl [create_bd_cell -type module -reference bx71_pl_ctrl bx71_pl_ctrl_0]

# 4. Backward-compatible HLS sweep_product (0x43C0_0000)
set sweep_prod [create_bd_cell -type ip -vlnv xilinx.com:hls:sweep_product:1.0 sweep_product_0]

# 5. Official Xilinx Streaming FFT Engine: axi_dma_fft (0x43C1_0000) <-> xfft v9.1
set dma_fft [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma:7.1 axi_dma_fft]
set_property -dict [list \
    CONFIG.c_include_sg {0} \
    CONFIG.c_sg_length_width {23} \
    CONFIG.c_m_axi_mm2s_data_width {64} \
    CONFIG.c_m_axis_mm2s_tdata_width {64} \
    CONFIG.c_mm2s_burst_size {16} \
    CONFIG.c_m_axi_s2mm_data_width {64} \
    CONFIG.c_s_axis_s2mm_tdata_width {64} \
    CONFIG.c_s2mm_burst_size {16} \
    CONFIG.c_include_mm2s {1} \
    CONFIG.c_include_s2mm {1} \
] $dma_fft

set xfft [create_bd_cell -type ip -vlnv xilinx.com:ip:xfft:9.1 xfft_0]
set_property -dict [list \
    CONFIG.transform_length {16384} \
    CONFIG.run_time_configurable_transform_length {true} \
    CONFIG.implementation_options {radix_4_burst_io} \
    CONFIG.data_format {floating_point} \
    CONFIG.input_width {32} \
    CONFIG.phase_factor_width {24} \
    CONFIG.throttle_scheme {nonrealtime} \
    CONFIG.output_ordering {natural_order} \
    CONFIG.aresetn {true} \
    CONFIG.xk_index {false} \
] $xfft

# 6. Official Xilinx 50 MHz DDS (up to 1 MHz+ clean waveform) + Official Async FIFOs + AXI DMA S2MM
set dds_cfg_fifo [create_bd_cell -type ip -vlnv xilinx.com:ip:axis_data_fifo:2.0 dds_cfg_fifo]
set_property -dict [list \
    CONFIG.IS_ACLK_ASYNC {1} \
    CONFIG.FIFO_DEPTH {16} \
    CONFIG.TDATA_NUM_BYTES {4} \
] $dds_cfg_fifo

set dds [create_bd_cell -type ip -vlnv xilinx.com:ip:dds_compiler:6.0 dds_compiler_0]
set_property -dict [list \
    CONFIG.PartsPresent {Phase_Generator_and_SIN_COS_LUT} \
    CONFIG.DDS_Clock_Rate {50} \
    CONFIG.Parameter_Entry {Hardware_Parameters} \
    CONFIG.Phase_Width {32} \
    CONFIG.Output_Width {16} \
    CONFIG.Phase_Increment {Programmable} \
    CONFIG.Output_Selection {Sine} \
    CONFIG.Has_Phase_Out {true} \
    CONFIG.Has_ARESETn {true} \
    CONFIG.Has_TREADY {false} \
    CONFIG.Noise_Shaping {Taylor_Series_Corrected} \
    CONFIG.Amplitude_Mode {Full_Range} \
    CONFIG.PINC1 {00000000100000110001001001101111} \
] $dds

set dds_cap [create_bd_cell -type module -reference dds_wave_capture dds_wave_capture_0]

set cap_fifo [create_bd_cell -type ip -vlnv xilinx.com:ip:axis_data_fifo:2.0 dds_cap_fifo]
set_property -dict [list \
    CONFIG.IS_ACLK_ASYNC {1} \
    CONFIG.FIFO_DEPTH {2048} \
    CONFIG.TDATA_NUM_BYTES {4} \
    CONFIG.HAS_TLAST {1} \
] $cap_fifo

set dma_cap [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma:7.1 axi_dma_cap]
set_property -dict [list \
    CONFIG.c_include_sg {0} \
    CONFIG.c_sg_length_width {23} \
    CONFIG.c_include_mm2s {0} \
    CONFIG.c_include_s2mm {1} \
    CONFIG.c_m_axi_s2mm_data_width {64} \
    CONFIG.c_s_axis_s2mm_tdata_width {32} \
    CONFIG.c_s2mm_burst_size {32} \
] $dma_cap

# 7. Official Xilinx HDMI Display Pipeline (720p60, isolated on HP1)
set vdma [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_vdma:6.3 axi_vdma_hdmi]
set_property -dict [list \
    CONFIG.c_include_s2mm {0} \
    CONFIG.c_include_mm2s {1} \
    CONFIG.c_num_fstores {3} \
    CONFIG.c_m_axi_mm2s_data_width {64} \
    CONFIG.c_m_axis_mm2s_tdata_width {24} \
    CONFIG.c_mm2s_linebuffer_depth {2048} \
    CONFIG.c_mm2s_max_burst_length {32} \
    CONFIG.c_include_mm2s_dre {1} \
] $vdma

set vtc [create_bd_cell -type ip -vlnv xilinx.com:ip:v_tc:6.2 v_tc_hdmi]
set_property -dict [list \
    CONFIG.enable_detection {false} \
    CONFIG.enable_generation {true} \
    CONFIG.HAS_AXI4_LITE {true} \
    CONFIG.VIDEO_MODE {720p} \
    CONFIG.GEN_F0_VSYNC_VSTART {724} \
    CONFIG.GEN_F0_VSYNC_VEND {729} \
    CONFIG.GEN_F0_VFRAME_SIZE {750} \
    CONFIG.GEN_F0_VSYNC_HSTART {1280} \
    CONFIG.GEN_F0_VSYNC_HEND {1280} \
    CONFIG.GEN_HACTIVE_SIZE {1280} \
    CONFIG.GEN_VACTIVE_SIZE {720} \
    CONFIG.GEN_HSYNC_START {1390} \
    CONFIG.GEN_HSYNC_END {1430} \
    CONFIG.GEN_HFRAME_SIZE {1650} \
] $vtc

set vid_out [create_bd_cell -type ip -vlnv xilinx.com:ip:v_axi4s_vid_out:4.0 v_axi4s_vid_out_0]
set_property -dict [list \
    CONFIG.C_HAS_ASYNC_CLK {1} \
    CONFIG.C_S_AXIS_VIDEO_FORMAT {2} \
    CONFIG.C_ADDR_WIDTH {11} \
    CONFIG.C_VTG_MASTER_SLAVE {1} \
] $vid_out

set dvi_tx [create_bd_cell -type module -reference rgb2dvi_tx rgb2dvi_tx_0]

# 8. SmartConnect Interconnects
set ctrl_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect:1.0 control_axi]
set_property -dict {CONFIG.NUM_SI 1 CONFIG.NUM_MI 6 CONFIG.NUM_CLKS 1} $ctrl_axi

set dsp_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect:1.0 ddr_dsp_axi]
set_property -dict {CONFIG.NUM_SI 4 CONFIG.NUM_MI 1 CONFIG.NUM_CLKS 1} $dsp_axi

set disp_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect:1.0 ddr_disp_axi]
set_property -dict {CONFIG.NUM_SI 1 CONFIG.NUM_MI 1 CONFIG.NUM_CLKS 1} $disp_axi

# 9. Interrupt Aggregator -> PS IRQ_F2P[4:0]
set irq_cat [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconcat:2.1 irq_concat]
set_property -dict {CONFIG.NUM_PORTS 5} $irq_cat

# 10. External Ports
create_bd_intf_port -mode Master -vlnv xilinx.com:interface:ddrx_rtl:1.0 DDR
create_bd_intf_port -mode Master -vlnv xilinx.com:display_processing_system7:fixedio_rtl:1.0 FIXED_IO
create_bd_port -dir O tmds_clk_p
create_bd_port -dir O tmds_clk_n
create_bd_port -dir O -from 2 -to 0 tmds_data_p
create_bd_port -dir O -from 2 -to 0 tmds_data_n

# 11. Interface Connections
connect_bd_intf_net [get_bd_intf_ports DDR] [get_bd_intf_pins $ps/DDR]
connect_bd_intf_net [get_bd_intf_ports FIXED_IO] [get_bd_intf_pins $ps/FIXED_IO]

connect_bd_intf_net [get_bd_intf_pins $ps/M_AXI_GP0]     [get_bd_intf_pins $ctrl_axi/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M00_AXI] [get_bd_intf_pins $sweep_prod/s_axi_control]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M01_AXI] [get_bd_intf_pins $dma_fft/S_AXI_LITE]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M02_AXI] [get_bd_intf_pins $vdma/S_AXI_LITE]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M03_AXI] [get_bd_intf_pins $vtc/ctrl]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M04_AXI] [get_bd_intf_pins $pl_ctrl/s_axi]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M05_AXI] [get_bd_intf_pins $dma_cap/S_AXI_LITE]

connect_bd_intf_net [get_bd_intf_pins $sweep_prod/m_axi_ddr] [get_bd_intf_pins $dsp_axi/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins $dma_fft/M_AXI_MM2S]   [get_bd_intf_pins $dsp_axi/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins $dma_fft/M_AXI_S2MM]   [get_bd_intf_pins $dsp_axi/S02_AXI]
connect_bd_intf_net [get_bd_intf_pins $dma_cap/M_AXI_S2MM]   [get_bd_intf_pins $dsp_axi/S03_AXI]
connect_bd_intf_net [get_bd_intf_pins $dsp_axi/M00_AXI]      [get_bd_intf_pins $ps/S_AXI_HP0]

connect_bd_intf_net [get_bd_intf_pins $vdma/M_AXI_MM2S]  [get_bd_intf_pins $disp_axi/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins $disp_axi/M00_AXI] [get_bd_intf_pins $ps/S_AXI_HP1]

# xfft streaming connections
connect_bd_intf_net [get_bd_intf_pins $dma_fft/M_AXIS_MM2S]  [get_bd_intf_pins $xfft/S_AXIS_DATA]
connect_bd_intf_net [get_bd_intf_pins $xfft/M_AXIS_DATA]     [get_bd_intf_pins $dma_fft/S_AXIS_S2MM]
connect_bd_intf_net [get_bd_intf_pins $pl_ctrl/m_axis_fft_cfg] [get_bd_intf_pins $xfft/S_AXIS_CONFIG]

# DDS 1 MHz loopback streaming connections (100M -> async FIFO -> 50M DDS -> capture -> async FIFO -> 100M DMA)
connect_bd_intf_net [get_bd_intf_pins $pl_ctrl/m_axis_dds_cfg] [get_bd_intf_pins $dds_cfg_fifo/S_AXIS]
connect_bd_intf_net [get_bd_intf_pins $dds_cfg_fifo/M_AXIS]    [get_bd_intf_pins $dds/S_AXIS_CONFIG]
connect_bd_intf_net [get_bd_intf_pins $dds/M_AXIS_DATA]        [get_bd_intf_pins $dds_cap/s_axis_dds_data]
connect_bd_intf_net [get_bd_intf_pins $dds/M_AXIS_PHASE]       [get_bd_intf_pins $dds_cap/s_axis_dds_phase]
connect_bd_intf_net [get_bd_intf_pins $dds_cap/m_axis_cap]     [get_bd_intf_pins $cap_fifo/S_AXIS]
connect_bd_intf_net [get_bd_intf_pins $cap_fifo/M_AXIS]        [get_bd_intf_pins $dma_cap/S_AXIS_S2MM]

# DDS control wires
connect_bd_net [get_bd_pins $pl_ctrl/dds_wave_type]    [get_bd_pins $dds_cap/wave_type]
connect_bd_net [get_bd_pins $pl_ctrl/dds_enable]       [get_bd_pins $dds_cap/dds_enable]
connect_bd_net [get_bd_pins $pl_ctrl/dds_loopback_sel] [get_bd_pins $dds_cap/loopback_sel]
connect_bd_net [get_bd_pins $pl_ctrl/dds_gain_q15]     [get_bd_pins $dds_cap/gain_q15]
connect_bd_net [get_bd_pins $pl_ctrl/dds_sample_div]   [get_bd_pins $dds_cap/sample_div]
connect_bd_net [get_bd_pins $pl_ctrl/cap_len]          [get_bd_pins $dds_cap/cap_len]
connect_bd_net [get_bd_pins $pl_ctrl/cap_start_tog]    [get_bd_pins $dds_cap/cap_start_tog]
connect_bd_net [get_bd_pins $dds_cap/cap_busy]         [get_bd_pins $pl_ctrl/cap_busy_50m]
connect_bd_net [get_bd_pins $dds_cap/cap_done_tog]     [get_bd_pins $pl_ctrl/cap_done_tog_50m]
connect_bd_net [get_bd_pins $const_zero16/dout]        [get_bd_pins $dds_cap/ext_adc_data]
connect_bd_net [get_bd_pins $const_zero1/dout]         [get_bd_pins $dds_cap/ext_adc_valid]

# HDMI video pipeline connections
connect_bd_intf_net [get_bd_intf_pins $vdma/M_AXIS_MM2S] [get_bd_intf_pins $vid_out/video_in]
connect_bd_intf_net [get_bd_intf_pins $vtc/vtiming_out]  [get_bd_intf_pins $vid_out/vtiming_in]

connect_bd_net [get_bd_pins $vid_out/vid_data]         [get_bd_pins $dvi_tx/vid_data]
connect_bd_net [get_bd_pins $vid_out/vid_hsync]        [get_bd_pins $dvi_tx/vid_hsync]
connect_bd_net [get_bd_pins $vid_out/vid_vsync]        [get_bd_pins $dvi_tx/vid_vsync]
connect_bd_net [get_bd_pins $vid_out/vid_active_video] [get_bd_pins $dvi_tx/vid_active]
connect_bd_net [get_bd_pins $vid_out/vtg_ce]           [get_bd_pins $vtc/gen_clken]
connect_bd_net [get_bd_pins $pl_ctrl/hdmi_test_pat_en] [get_bd_pins $dvi_tx/test_pat_en]
connect_bd_net [get_bd_pins $vid_out/locked]           [get_bd_pins $pl_ctrl/hdmi_vid_locked]

connect_bd_net [get_bd_pins $dvi_tx/tmds_clk_p]  [get_bd_ports tmds_clk_p]
connect_bd_net [get_bd_pins $dvi_tx/tmds_clk_n]  [get_bd_ports tmds_clk_n]
connect_bd_net [get_bd_pins $dvi_tx/tmds_data_p] [get_bd_ports tmds_data_p]
connect_bd_net [get_bd_pins $dvi_tx/tmds_data_n] [get_bd_ports tmds_data_n]

# 12. Clocks & Resets Wiring
# 100 MHz AXI/DSP clock domain
connect_bd_net [get_bd_pins $ps/FCLK_CLK0] \
    [get_bd_pins $ps/M_AXI_GP0_ACLK] \
    [get_bd_pins $ps/S_AXI_HP0_ACLK] \
    [get_bd_pins $ps/S_AXI_HP1_ACLK] \
    [get_bd_pins $rst_axi/slowest_sync_clk] \
    [get_bd_pins $clk_hdmi/clk_in1] \
    [get_bd_pins $ctrl_axi/aclk] \
    [get_bd_pins $dsp_axi/aclk] \
    [get_bd_pins $disp_axi/aclk] \
    [get_bd_pins $pl_ctrl/s_axi_aclk] \
    [get_bd_pins $sweep_prod/ap_clk] \
    [get_bd_pins $dma_fft/s_axi_lite_aclk] \
    [get_bd_pins $dma_fft/m_axi_mm2s_aclk] \
    [get_bd_pins $dma_fft/m_axi_s2mm_aclk] \
    [get_bd_pins $xfft/aclk] \
    [get_bd_pins $dds_cfg_fifo/s_axis_aclk] \
    [get_bd_pins $cap_fifo/m_axis_aclk] \
    [get_bd_pins $dma_cap/s_axi_lite_aclk] \
    [get_bd_pins $dma_cap/m_axi_s2mm_aclk] \
    [get_bd_pins $vdma/s_axi_lite_aclk] \
    [get_bd_pins $vdma/m_axi_mm2s_aclk] \
    [get_bd_pins $vdma/m_axis_mm2s_aclk] \
    [get_bd_pins $vtc/s_axi_aclk] \
    [get_bd_pins $vid_out/aclk]

# 50 MHz DDS sampling clock domain
connect_bd_net [get_bd_pins $ps/FCLK_CLK1] \
    [get_bd_pins $rst_dds/slowest_sync_clk] \
    [get_bd_pins $dds_cfg_fifo/m_axis_aclk] \
    [get_bd_pins $dds/aclk] \
    [get_bd_pins $dds_cap/clk_50m] \
    [get_bd_pins $cap_fifo/s_axis_aclk]

# 74.25 MHz & 371.25 MHz HDMI pixel/serial clock domain
connect_bd_net [get_bd_pins $clk_hdmi/clk_out1] \
    [get_bd_pins $rst_pix/slowest_sync_clk] \
    [get_bd_pins $vtc/clk] \
    [get_bd_pins $vid_out/vid_io_out_clk] \
    [get_bd_pins $dvi_tx/pix_clk]

connect_bd_net [get_bd_pins $clk_hdmi/clk_out2] \
    [get_bd_pins $dvi_tx/ser_clk]

connect_bd_net [get_bd_pins $ps/FCLK_RESET0_N] \
    [get_bd_pins $rst_axi/ext_reset_in] \
    [get_bd_pins $rst_dds/ext_reset_in] \
    [get_bd_pins $clk_hdmi/resetn] \
    [get_bd_pins $rst_pix/ext_reset_in]

connect_bd_net [get_bd_pins $const_one/dout] \
    [get_bd_pins $rst_axi/dcm_locked] \
    [get_bd_pins $rst_dds/dcm_locked] \
    [get_bd_pins $vid_out/aclken] \
    [get_bd_pins $vid_out/vid_io_out_ce] \
    [get_bd_pins $vtc/clken] \
    [get_bd_pins $vtc/s_axi_aclken]

connect_bd_net [get_bd_pins $clk_hdmi/locked] [get_bd_pins $rst_pix/dcm_locked]

connect_bd_net [get_bd_pins $rst_axi/interconnect_aresetn] \
    [get_bd_pins $ctrl_axi/aresetn] \
    [get_bd_pins $dsp_axi/aresetn] \
    [get_bd_pins $disp_axi/aresetn]

connect_bd_net [get_bd_pins $rst_axi/peripheral_aresetn] \
    [get_bd_pins $pl_ctrl/s_axi_aresetn] \
    [get_bd_pins $sweep_prod/ap_rst_n] \
    [get_bd_pins $dma_fft/axi_resetn] \
    [get_bd_pins $xfft/aresetn] \
    [get_bd_pins $dds_cfg_fifo/s_axis_aresetn] \
    [get_bd_pins $dma_cap/axi_resetn] \
    [get_bd_pins $vdma/axi_resetn] \
    [get_bd_pins $vtc/s_axi_aresetn] \
    [get_bd_pins $vid_out/aresetn]

connect_bd_net [get_bd_pins $rst_dds/peripheral_aresetn] \
    [get_bd_pins $dds/aresetn] \
    [get_bd_pins $dds_cap/rst_50m_n] \
    [get_bd_pins $cap_fifo/s_axis_aresetn]

connect_bd_net [get_bd_pins $rst_pix/peripheral_aresetn] \
    [get_bd_pins $vtc/resetn] \
    [get_bd_pins $dvi_tx/rst_n]

connect_bd_net [get_bd_pins $rst_pix/peripheral_reset] \
    [get_bd_pins $vid_out/vid_io_out_reset]

# Interrupts -> IRQ_F2P[4:0]
connect_bd_net [get_bd_pins $dma_fft/mm2s_introut] [get_bd_pins $irq_cat/In0]
connect_bd_net [get_bd_pins $dma_fft/s2mm_introut] [get_bd_pins $irq_cat/In1]
connect_bd_net [get_bd_pins $vdma/mm2s_introut]    [get_bd_pins $irq_cat/In2]
connect_bd_net [get_bd_pins $vtc/irq]              [get_bd_pins $irq_cat/In3]
connect_bd_net [get_bd_pins $dma_cap/s2mm_introut] [get_bd_pins $irq_cat/In4]
connect_bd_net [get_bd_pins $irq_cat/dout]         [get_bd_pins $ps/IRQ_F2P]

# 13. Deterministic Address Map
assign_bd_address -offset 0x43C00000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $sweep_prod/s_axi_control/Reg]
assign_bd_address -offset 0x43C10000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $dma_fft/S_AXI_LITE/Reg]
assign_bd_address -offset 0x43C20000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $vdma/S_AXI_LITE/Reg]
assign_bd_address -offset 0x43C30000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $vtc/ctrl/Reg]
assign_bd_address -offset 0x43C40000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $pl_ctrl/s_axi/reg0]
assign_bd_address -offset 0x43C50000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $dma_cap/S_AXI_LITE/Reg]

assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $sweep_prod/Data_m_axi_ddr] [get_bd_addr_segs $ps/S_AXI_HP0/HP0_DDR_LOWOCM]
assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $dma_fft/Data_MM2S]        [get_bd_addr_segs $ps/S_AXI_HP0/HP0_DDR_LOWOCM]
assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $dma_fft/Data_S2MM]        [get_bd_addr_segs $ps/S_AXI_HP0/HP0_DDR_LOWOCM]
assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $dma_cap/Data_S2MM]        [get_bd_addr_segs $ps/S_AXI_HP0/HP0_DDR_LOWOCM]
assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $vdma/Data_MM2S]           [get_bd_addr_segs $ps/S_AXI_HP1/HP1_DDR_LOWOCM]

validate_bd_design
save_bd_design

set bd_file [get_files bx71_linux_bd.bd]
set_property synth_checkpoint_mode Hierarchical $bd_file
generate_target all $bd_file
add_files -norecurse [make_wrapper -files $bd_file -top]
set_property top bx71_linux_bd_wrapper [current_fileset]
update_compile_order -fileset sources_1

if {$mode eq {bit}} {
    launch_runs synth_1 -jobs 6
    wait_on_run synth_1
    if {[get_property PROGRESS [get_runs synth_1]] ne {100%}} {
        error "Synthesis failed: [get_property STATUS [get_runs synth_1]]"
    }
    launch_runs impl_1 -to_step write_bitstream -jobs 6
    wait_on_run impl_1
    set bit [file join [get_property DIRECTORY [get_runs impl_1]] bx71_linux_bd_wrapper.bit]
    if {![file isfile $bit] || [get_property PROGRESS [get_runs impl_1]] ne {100%}} {
        error "Implementation/bitstream failed: [get_property STATUS [get_runs impl_1]]"
    }
    open_run impl_1
    report_timing_summary -file [file join $out timing_summary.rpt]
    report_utilization -file [file join $out utilization.rpt]
    set setup [get_property SLACK [get_timing_paths -delay_type max -max_paths 1]]
    set hold [get_property SLACK [get_timing_paths -delay_type min -max_paths 1]]
    puts "Post-route timing: worst setup slack=$setup ns, worst hold slack=$hold ns"
    if {$setup < 0 || $hold < 0} {
        error "Timing closure failed: WNS=$setup ns, WHS=$hold ns"
    }
    file copy -force $bit [file join $out bx71_linux.bit]
    write_hw_platform -fixed -include_bit -force -file [file join $out bx71_linux.xsa]
}
puts "BX71 Linux PL ($mode) build complete in $out"
