# BX71-7020 · 单时钟双路采集。loopback 输出板卡镜像，interfaces 只验证外部转换器接口。
# GP0 配置并读回统计量，HP0 承载 AWG 和同步采集，HP1 专供 J3 屏幕。
set here [file dirname [file normalize [info script]]]
set hw_root [file normalize [file join $here ..]]
set repo_root [file normalize [file join $hw_root ..]]

set mode [expr {[llength $argv] ? [lindex $argv 0] : "loopback"}]
if {$mode ni {loopback interfaces} || [llength $argv] > 2} {
    error "Usage: build_bx71_linux.tcl -tclargs loopback|interfaces ?output_dir?"
}
set interfaces [expr {$mode eq "interfaces"}]
set out [expr {[llength $argv] == 2 ? [file normalize [lindex $argv 1]] : [file join $repo_root build $mode]}]
set part xc7z020clg400-2
file mkdir $out
create_project -force bx71_linux $out -part $part
# 多次比较时复用 Vivado 校验过的未变 IP，避免每次重做 DDR 互连和显示子系统。
if {[info exists ::env(BX71_IP_CACHE)] && $::env(BX71_IP_CACHE) ne ""} {
    config_ip_cache -use_cache_location [file normalize $::env(BX71_IP_CACHE)]
}
update_ip_catalog
set_property include_dirs [list [file join $here rtl]] [current_fileset]

set frontend [expr {$interfaces ? "bx71_fabric_io" : "bx71_fabric"}]
foreach file {bx71_pl_ctrl.v bx71_nco32.vh bx71_stream.vh bx71_precision.vh precision_coeffs.vh cic_coeffs.vh bx71_tone_windows.v
              bx71_tone_plan.v bx71_halfband.v sequence_bus.vh bx71_integrator.v
              bx71_pair_packets.v sine32.vh rgb_j3.v bx71_fabric.v} {
    add_files -norecurse [file join $here rtl $file]
}
if {$interfaces} {
    set_property file_type {Verilog Header} [get_files bx71_fabric.v]
    add_files -norecurse [file join $here rtl bx71_fabric_io.v]
}
add_files -fileset constrs_1 -norecurse [file join $here constraints bx71_j3.xdc]
update_compile_order -fileset sources_1

create_bd_design bx71_linux_bd

# 处理器与 100 MHz 采集时钟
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
]] $ps

# Clocks & Resets
set rst_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:proc_sys_reset:5.0 rst_axi]
set clk_panel [create_bd_cell -type ip -vlnv xilinx.com:ip:clk_wiz:6.0 clk_wiz_panel]
set_property -dict [list \
    CONFIG.PRIM_IN_FREQ {100.000} \
    CONFIG.PRIM_SOURCE {No_buffer} \
    CONFIG.CLKOUT1_USED {true} \
    CONFIG.CLKOUT1_REQUESTED_OUT_FREQ 33.333 \
    CONFIG.CLKOUT2_USED 0 \
    CONFIG.USE_LOCKED {true} \
    CONFIG.USE_RESET {true} \
    CONFIG.RESET_TYPE {ACTIVE_LOW} \
] $clk_panel
set rst_pix [create_bd_cell -type ip -vlnv xilinx.com:ip:proc_sys_reset:5.0 rst_pix]

set const_one [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconstant:1.1 const_one]
set_property -dict {CONFIG.CONST_WIDTH 1 CONFIG.CONST_VAL 1} $const_one
set const_zero1 [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconstant:1.1 const_zero1]
set_property -dict {CONFIG.CONST_WIDTH 1 CONFIG.CONST_VAL 0} $const_zero1

# Unified PL Control Core (0x43C4_0000)
set pl_ctrl [create_bd_cell -type module -reference bx71_pl_ctrl bx71_pl_ctrl_0]

# 任意波 DMA 仅从 DDR 取数，采集 DMA 仅向 DDR 写回。
set feed [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma:7.1 axi_dma_awg]
set_property -dict [list \
    CONFIG.c_include_sg {0} \
    CONFIG.c_sg_length_width {23} \
    CONFIG.c_m_axi_mm2s_data_width {64} \
    CONFIG.c_m_axis_mm2s_tdata_width {64} \
    CONFIG.c_mm2s_burst_size {16} \
    CONFIG.c_include_mm2s {1} \
    CONFIG.c_include_s2mm 0 \
] $feed

set dds_cap [create_bd_cell -type module -reference $frontend capture_0]
set packets [create_bd_cell -type module -reference bx71_pair_packets pair_packets_0]
set cap_fifo [create_bd_cell -type ip -vlnv xilinx.com:ip:axis_data_fifo:2.0 dds_cap_fifo]
set_property -dict [list \
    CONFIG.IS_ACLK_ASYNC 0 \
    CONFIG.FIFO_DEPTH 8192 \
    CONFIG.TDATA_NUM_BYTES 8 \
    CONFIG.HAS_TLAST 0 \
] $cap_fifo

set dma_cap [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_dma:7.1 axi_dma_cap]
set_property -dict [list \
    CONFIG.c_include_sg 1 \
    CONFIG.c_sg_include_stscntrl_strm {0} \
    CONFIG.c_sg_length_width {23} \
    CONFIG.c_include_mm2s {0} \
    CONFIG.c_include_s2mm {1} \
    CONFIG.c_m_axi_s2mm_data_width {64} \
    CONFIG.c_s_axis_s2mm_tdata_width 64 \
    CONFIG.c_s2mm_burst_size {32} \
] $dma_cap


# J3 显示与触摸
set vdma [create_bd_cell -type ip -vlnv xilinx.com:ip:axi_vdma:6.3 axi_vdma_panel]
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

set_property CONFIG.c_use_fsync 0 $vdma
set vtc [create_bd_cell -type ip -vlnv xilinx.com:ip:v_tc:6.2 v_tc_panel]
set_property -dict [list CONFIG.enable_detection false CONFIG.enable_generation true \
    CONFIG.HAS_AXI4_LITE true CONFIG.VIDEO_MODE Custom \
    CONFIG.GEN_HACTIVE_SIZE 800 CONFIG.GEN_VACTIVE_SIZE 480 \
    CONFIG.GEN_HSYNC_START 840 CONFIG.GEN_HSYNC_END 888 CONFIG.GEN_HFRAME_SIZE 1056 \
    CONFIG.GEN_F0_VSYNC_VSTART 493 CONFIG.GEN_F0_VSYNC_VEND 496 \
    CONFIG.GEN_F0_VFRAME_SIZE 525 CONFIG.GEN_F0_VSYNC_HSTART 800 \
    CONFIG.GEN_F0_VSYNC_HEND 800] $vtc

set vid_out [create_bd_cell -type ip -vlnv xilinx.com:ip:v_axi4s_vid_out:4.0 v_axi4s_vid_out_0]
set_property -dict [list \
    CONFIG.C_HAS_ASYNC_CLK {1} \
    CONFIG.C_S_AXIS_VIDEO_FORMAT {2} \
    CONFIG.C_ADDR_WIDTH {11} \
    CONFIG.C_VTG_MASTER_SLAVE {1} \
] $vid_out

set panel_tx [create_bd_cell -type module -reference rgb_j3 rgb_j3_0]
set_property CONFIG.PL_VERSION 0x00050200 $pl_ctrl
set_property CONFIG.PL_CAPABILITIES [expr {$interfaces ? 0x77be8 : 0x76be8}] $pl_ctrl
foreach pin {tp_scl tp_sda tp_int} {
    connect_bd_net [get_bd_pins $pl_ctrl/$pin] [create_bd_port -dir IO $pin]
}
connect_bd_net [get_bd_pins $pl_ctrl/tp_rst_n] [create_bd_port -dir O tp_rst_n]

# SmartConnect Interconnects
set ctrl_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect:1.0 control_axi]
set_property -dict [list CONFIG.NUM_SI 1 CONFIG.NUM_MI 6 CONFIG.NUM_CLKS 1] $ctrl_axi

set dsp_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect:1.0 ddr_dsp_axi]
set_property -dict [list CONFIG.NUM_SI 3 CONFIG.NUM_MI 1 CONFIG.NUM_CLKS 1] $dsp_axi

set disp_axi [create_bd_cell -type ip -vlnv xilinx.com:ip:smartconnect:1.0 ddr_disp_axi]
set_property -dict {CONFIG.NUM_SI 1 CONFIG.NUM_MI 1 CONFIG.NUM_CLKS 1} $disp_axi

# Interrupt Aggregator -> PS IRQ_F2P[4:0]
set irq_cat [create_bd_cell -type ip -vlnv xilinx.com:ip:xlconcat:2.1 irq_concat]
set_property -dict {CONFIG.NUM_PORTS 5} $irq_cat

# External Ports
create_bd_intf_port -mode Master -vlnv xilinx.com:interface:ddrx_rtl:1.0 DDR
create_bd_intf_port -mode Master -vlnv xilinx.com:display_processing_system7:fixedio_rtl:1.0 FIXED_IO
create_bd_port -dir O -from 15 -to 0 lcd_rgb
foreach pin {lcd_pclk lcd_de lcd_hsync lcd_vsync lcd_bl} { create_bd_port -dir O $pin }

# Interface Connections
connect_bd_intf_net [get_bd_intf_ports DDR] [get_bd_intf_pins $ps/DDR]
connect_bd_intf_net [get_bd_intf_ports FIXED_IO] [get_bd_intf_pins $ps/FIXED_IO]

connect_bd_intf_net [get_bd_intf_pins $ps/M_AXI_GP0]     [get_bd_intf_pins $ctrl_axi/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M00_AXI] [get_bd_intf_pins $feed/S_AXI_LITE]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M01_AXI] [get_bd_intf_pins $vdma/S_AXI_LITE]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M02_AXI] [get_bd_intf_pins $vtc/ctrl]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M03_AXI] [get_bd_intf_pins $pl_ctrl/s_axi]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M04_AXI] [get_bd_intf_pins $dma_cap/S_AXI_LITE]
connect_bd_intf_net [get_bd_intf_pins $ctrl_axi/M05_AXI] [get_bd_intf_pins $dds_cap/s_axi]

connect_bd_intf_net [get_bd_intf_pins $feed/M_AXI_MM2S]   [get_bd_intf_pins $dsp_axi/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins $dma_cap/M_AXI_S2MM]   [get_bd_intf_pins $dsp_axi/S01_AXI]
connect_bd_intf_net [get_bd_intf_pins $dma_cap/M_AXI_SG] [get_bd_intf_pins $dsp_axi/S02_AXI]
connect_bd_intf_net [get_bd_intf_pins $dsp_axi/M00_AXI]      [get_bd_intf_pins $ps/S_AXI_HP0]

connect_bd_intf_net [get_bd_intf_pins $vdma/M_AXI_MM2S]  [get_bd_intf_pins $disp_axi/S00_AXI]
connect_bd_intf_net [get_bd_intf_pins $disp_axi/M00_AXI] [get_bd_intf_pins $ps/S_AXI_HP1]

connect_bd_intf_net [get_bd_intf_pins $feed/M_AXIS_MM2S] [get_bd_intf_pins $dds_cap/s_axis_feed]

# 统一前端逐字接收 24 个配置半字，最后一个提交字同时切换两路输出。
connect_bd_intf_net [get_bd_intf_pins $pl_ctrl/m_axis_dds_cfg] [get_bd_intf_pins $dds_cap/s_axis_cfg]
connect_bd_intf_net [get_bd_intf_pins $dds_cap/m_axis_cap]     [get_bd_intf_pins $cap_fifo/S_AXIS]
connect_bd_net [get_bd_pins $pl_ctrl/dds_sample_div]   [get_bd_pins $dds_cap/sample_div]
connect_bd_net [get_bd_pins $pl_ctrl/cap_len]          [get_bd_pins $dds_cap/cap_len]
connect_bd_net [get_bd_pins $dds_cap/cap_busy]         [get_bd_pins $pl_ctrl/cap_busy]
connect_bd_net [get_bd_pins $dds_cap/cap_done_tog]     [get_bd_pins $pl_ctrl/cap_done_tog]
connect_bd_intf_net [get_bd_intf_pins $cap_fifo/M_AXIS] [get_bd_intf_pins $packets/s_axis]
connect_bd_intf_net [get_bd_intf_pins $packets/m_axis] [get_bd_intf_pins $dma_cap/S_AXIS_S2MM]
connect_bd_net [get_bd_pins $pl_ctrl/cap_len] [get_bd_pins $packets/cap_len]
connect_bd_net [get_bd_pins $ps/FCLK_CLK0] [get_bd_pins $packets/clk]
connect_bd_net [get_bd_pins $rst_axi/peripheral_aresetn] [get_bd_pins $packets/rst_n]
# J3 video pipeline connections
connect_bd_intf_net [get_bd_intf_pins $vdma/M_AXIS_MM2S] [get_bd_intf_pins $vid_out/video_in]
connect_bd_intf_net [get_bd_intf_pins $vtc/vtiming_out]  [get_bd_intf_pins $vid_out/vtiming_in]

connect_bd_net [get_bd_pins $vid_out/vid_data]         [get_bd_pins $panel_tx/vid_data]
connect_bd_net [get_bd_pins $vid_out/vid_hsync]        [get_bd_pins $panel_tx/vid_hsync]
connect_bd_net [get_bd_pins $vid_out/vid_vsync]        [get_bd_pins $panel_tx/vid_vsync]
connect_bd_net [get_bd_pins $vid_out/vid_active_video] [get_bd_pins $panel_tx/vid_active]
connect_bd_net [get_bd_pins $vid_out/vtg_ce]           [get_bd_pins $vtc/gen_clken]
connect_bd_net [get_bd_pins $pl_ctrl/panel_test_pat_en] [get_bd_pins $panel_tx/test_pat_en]
connect_bd_net [get_bd_pins $vid_out/locked]           [get_bd_pins $pl_ctrl/panel_vid_locked]

foreach pin {lcd_rgb lcd_pclk lcd_de lcd_hsync lcd_vsync lcd_bl} {
    connect_bd_net [get_bd_pins $panel_tx/$pin] [get_bd_ports $pin]
}

# Clocks & Resets Wiring
# 100 MHz AXI/DSP clock domain
connect_bd_net [get_bd_pins $ps/FCLK_CLK0] \
    [get_bd_pins $ps/M_AXI_GP0_ACLK] \
    [get_bd_pins $ps/S_AXI_HP0_ACLK] \
    [get_bd_pins $ps/S_AXI_HP1_ACLK] \
    [get_bd_pins $rst_axi/slowest_sync_clk] \
    [get_bd_pins $clk_panel/clk_in1] \
    [get_bd_pins $ctrl_axi/aclk] \
    [get_bd_pins $dsp_axi/aclk] \
    [get_bd_pins $disp_axi/aclk] \
    [get_bd_pins $pl_ctrl/s_axi_aclk] \
    [get_bd_pins $dds_cap/s_axi_aclk] \
    [get_bd_pins $feed/s_axi_lite_aclk] \
    [get_bd_pins $feed/m_axi_mm2s_aclk] \
    [get_bd_pins $dma_cap/s_axi_lite_aclk] \
    [get_bd_pins $dma_cap/m_axi_s2mm_aclk] \
    [get_bd_pins $vdma/s_axi_lite_aclk] \
    [get_bd_pins $vdma/m_axi_mm2s_aclk] \
    [get_bd_pins $vdma/m_axis_mm2s_aclk] \
    [get_bd_pins $vtc/s_axi_aclk] \
    [get_bd_pins $vid_out/aclk]

connect_bd_net [get_bd_pins $ps/FCLK_CLK0] [get_bd_pins $dma_cap/m_axi_sg_aclk]
# 同钟 AXIS FIFO 只有一个时钟端，数据进出都使用 FCLK_CLK0。
connect_bd_net [get_bd_pins $ps/FCLK_CLK0] [get_bd_pins $cap_fifo/s_axis_aclk]
connect_bd_net [get_bd_pins $clk_panel/clk_out1] \
    [get_bd_pins $rst_pix/slowest_sync_clk] \
    [get_bd_pins $vtc/clk] \
    [get_bd_pins $vid_out/vid_io_out_clk] \
    [get_bd_pins $panel_tx/pix_clk]


connect_bd_net [get_bd_pins $ps/FCLK_RESET0_N] \
    [get_bd_pins $rst_axi/ext_reset_in] \
    [get_bd_pins $clk_panel/resetn] \
    [get_bd_pins $rst_pix/ext_reset_in]

connect_bd_net [get_bd_pins $const_one/dout] \
    [get_bd_pins $rst_axi/dcm_locked] \
    [get_bd_pins $vid_out/aclken] \
    [get_bd_pins $vid_out/vid_io_out_ce] \
    [get_bd_pins $vtc/clken] \
    [get_bd_pins $vtc/s_axi_aclken]

connect_bd_net [get_bd_pins $clk_panel/locked] [get_bd_pins $rst_pix/dcm_locked]

connect_bd_net [get_bd_pins $rst_axi/interconnect_aresetn] \
    [get_bd_pins $ctrl_axi/aresetn] \
    [get_bd_pins $dsp_axi/aresetn] \
    [get_bd_pins $disp_axi/aresetn]

connect_bd_net [get_bd_pins $rst_axi/peripheral_aresetn] \
    [get_bd_pins $pl_ctrl/s_axi_aresetn] \
    [get_bd_pins $dds_cap/s_axi_aresetn] \
    [get_bd_pins $feed/axi_resetn] \
    [get_bd_pins $dma_cap/axi_resetn] \
    [get_bd_pins $vdma/axi_resetn] \
    [get_bd_pins $vtc/s_axi_aresetn] \
    [get_bd_pins $vid_out/aresetn]

connect_bd_net [get_bd_pins $dds_cap/fifo_reset_n] [get_bd_pins $cap_fifo/s_axis_aresetn]

connect_bd_net [get_bd_pins $rst_pix/peripheral_aresetn] \
    [get_bd_pins $vtc/resetn] \
    [get_bd_pins $panel_tx/rst_n]

connect_bd_net [get_bd_pins $rst_pix/peripheral_reset] \
    [get_bd_pins $vid_out/vid_io_out_reset]

# Interrupts -> IRQ_F2P[4:0]
connect_bd_net [get_bd_pins $feed/mm2s_introut] [get_bd_pins $irq_cat/In0]
connect_bd_net [get_bd_pins $const_zero1/dout] [get_bd_pins $irq_cat/In1]
connect_bd_net [get_bd_pins $vdma/mm2s_introut]    [get_bd_pins $irq_cat/In2]
connect_bd_net [get_bd_pins $vtc/irq]              [get_bd_pins $irq_cat/In3]
connect_bd_net [get_bd_pins $dma_cap/s2mm_introut] [get_bd_pins $irq_cat/In4]
connect_bd_net [get_bd_pins $irq_cat/dout]         [get_bd_pins $ps/IRQ_F2P]

# Deterministic Address Map
assign_bd_address -offset 0x43C10000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $feed/S_AXI_LITE/Reg]
assign_bd_address -offset 0x43C20000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $vdma/S_AXI_LITE/Reg]
assign_bd_address -offset 0x43C30000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $vtc/ctrl/Reg]
assign_bd_address -offset 0x43C40000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $pl_ctrl/s_axi/reg0]
assign_bd_address -offset 0x43C50000 -range 64K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $dma_cap/S_AXI_LITE/Reg]
assign_bd_address -offset 0x43C80000 -range 256K -target_address_space [get_bd_addr_spaces $ps/Data] [get_bd_addr_segs $dds_cap/s_axi/reg0]

assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $feed/Data_MM2S]        [get_bd_addr_segs $ps/S_AXI_HP0/HP0_DDR_LOWOCM]
assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $dma_cap/Data_S2MM]        [get_bd_addr_segs $ps/S_AXI_HP0/HP0_DDR_LOWOCM]
assign_bd_address -offset 0x00000000 -range 512M -target_address_space [get_bd_addr_spaces $vdma/Data_MM2S]           [get_bd_addr_segs $ps/S_AXI_HP1/HP1_DDR_LOWOCM]

assign_bd_address -offset 0 -range 512M -target_address_space [get_bd_addr_spaces $dma_cap/Data_SG] [get_bd_addr_segs $ps/S_AXI_HP0/HP0_DDR_LOWOCM]
if {$interfaces} {
    # Board boundary only. Export logical streams and a single source clock.
    # A device-specific PHY must supply its own pin and timing constraints.
    foreach {endpoint name role} {s_axis_adc S_AXIS_ADC Slave m_axis_dac M_AXIS_DAC Master} {
        set port [create_bd_intf_port -mode $role -vlnv xilinx.com:interface:axis_rtl:1.0 $name]
        # The master inherits its interface metadata from the source module.
        if {$role eq "Slave"} {
            set_property -dict {CONFIG.TDATA_NUM_BYTES 8 CONFIG.HAS_TREADY 1 CONFIG.HAS_TLAST 0} $port
        }
        connect_bd_intf_net $port [get_bd_intf_pins $dds_cap/$endpoint]
    }
    foreach {pin direction width} {link_ready I 1 adc_overrange I 2 dac_enable O 2 link_fault O 4} {
        if {$width==1} {
            set port [create_bd_port -dir $direction $pin]
        } else {
            set port [create_bd_port -dir $direction -from [expr {$width-1}] -to 0 $pin]
        }
        connect_bd_net $port [get_bd_pins $dds_cap/$pin]
    }
    set convclk [create_bd_port -dir O -type clk converter_clk]
    set convreset [create_bd_port -dir O -type rst converter_resetn]
    set_property CONFIG.POLARITY ACTIVE_LOW $convreset
    set_property CONFIG.ASSOCIATED_BUSIF {S_AXIS_ADC:M_AXIS_DAC} $convclk
    set_property CONFIG.ASSOCIATED_RESET converter_resetn $convclk
    connect_bd_net $convclk [get_bd_pins $ps/FCLK_CLK0]
    connect_bd_net $convreset [get_bd_pins $rst_axi/peripheral_aresetn]
}
validate_bd_design
foreach {cell param expected} [list $ctrl_axi NUM_MI 6 $dsp_axi NUM_SI 3] {
    if {[get_property CONFIG.$param $cell] != $expected} {error "PL readback $cell $param"}
}
if {[llength [get_bd_cells -quiet *fft*]] || [get_property CONFIG.c_include_s2mm $feed] ||
    [llength [get_bd_intf_pins -quiet $feed/M_AXI_S2MM]] ||
    ![llength [get_bd_intf_nets -of_objects [get_bd_intf_pins $dds_cap/s_axis_feed]]]} {
    error "Fabric must have exactly one AWG stream and no FFT"
}
if {[get_property CONFIG.IS_ACLK_ASYNC $cap_fifo] != 0} {
    error "Capture FIFO clock mode disagrees with frontend"
}
foreach pin [list $pl_ctrl/s_axi_aclk $dds_cap/s_axi_aclk $cap_fifo/s_axis_aclk $packets/clk] {
    if {[get_bd_nets -of_objects [get_bd_pins $pin]] ne [get_bd_nets -of_objects [get_bd_pins $ps/FCLK_CLK0]]} {
        error "Unified capture must share FCLK_CLK0: $pin"
    }
}
foreach {cell key expected} [list $cap_fifo TDATA_NUM_BYTES 8 $dma_cap c_s_axis_s2mm_tdata_width 64 $dma_cap c_m_axi_s2mm_data_width 64 $dma_cap c_include_sg 1] {
    set actual [get_property CONFIG.$key $cell]
    puts "Duplex $cell $key=$actual"
    if {$actual != $expected} { error "Invalid duplex configuration $key=$actual" }
}
save_bd_design
if {$interfaces} {
    foreach name {S_AXIS_ADC M_AXIS_DAC} {
        set bytes [get_property CONFIG.TDATA_NUM_BYTES [get_bd_intf_ports $name]]
        set ready [get_property CONFIG.HAS_TREADY [get_bd_intf_ports $name]]
        set last [get_property CONFIG.HAS_TLAST [get_bd_intf_ports $name]]
        puts "Converter $name width=$bytes bytes TREADY=$ready TLAST=$last"
        if {$bytes != 8 || !$ready || $last} {error "Expected continuous 64-bit converter stream"}
    }
    puts "Converter clock [get_property CONFIG.FREQ_HZ [get_bd_ports converter_clk]] Hz"
    if {[get_property CONFIG.FREQ_HZ [get_bd_ports converter_clk]] != 100000000} {error "Unexpected converter clock"}
    puts "BX71_CONVERTER_BD_PASS"
    return
}

set bd_file [get_files bx71_linux_bd.bd]
set_property synth_checkpoint_mode Hierarchical $bd_file
generate_target all $bd_file
add_files -norecurse [make_wrapper -files $bd_file -top]
set_property top bx71_linux_bd_wrapper [current_fileset]
update_compile_order -fileset sources_1

# jobs 控制同时综合的独立 IP 数。内存紧张时可在启动 Vivado 前把 BX71_JOBS 设为 1 或 2。
set jobs 6
if {[info exists ::env(BX71_JOBS)]} {
    set jobs $::env(BX71_JOBS)
    if {![string is integer -strict $jobs] || $jobs < 1} {
        error "BX71_JOBS must be a positive integer"
    }
}
# 布局前预留裕量，布线后恢复用户时钟约束再验收。
set_property STEPS.PLACE_DESIGN.TCL.PRE [file join $here reserve_margin.tcl] [get_runs impl_1]
set_property STEPS.ROUTE_DESIGN.TCL.POST [file join $here restore_margin.tcl] [get_runs impl_1]
set_property STEPS.PHYS_OPT_DESIGN.ARGS.DIRECTIVE AggressiveExplore [get_runs impl_1]
set_property STEPS.ROUTE_DESIGN.ARGS.DIRECTIVE Explore [get_runs impl_1]
launch_runs synth_1 -jobs $jobs
wait_on_run synth_1
if {[get_property PROGRESS [get_runs synth_1]] ne {100%}} {
    error "Synthesis failed: [get_property STATUS [get_runs synth_1]]"
}
launch_runs impl_1 -to_step write_bitstream -jobs $jobs
wait_on_run impl_1
set bit [file join [get_property DIRECTORY [get_runs impl_1]] bx71_linux_bd_wrapper.bit]
if {![file isfile $bit] || [get_property PROGRESS [get_runs impl_1]] ne {100%}} {
    error "Implementation/bitstream failed: [get_property STATUS [get_runs impl_1]]"
}
open_run impl_1
if {[llength [get_cells -quiet -hierarchical -filter {NAME =~ *fft_wide* || REF_NAME =~ *xfft* || NAME =~ *axi_dma_awg*/*s2mm*}]]} {error "Unexpected FFT or AWG receive logic"}
report_route_status -file [file join $out route.rpt]
report_bus_skew -file [file join $out bus_skew.rpt]
report_timing_summary -file [file join $out timing_summary.rpt]
report_utilization -file [file join $out utilization.rpt]
report_utilization -hierarchical -hierarchical_depth 3 -file [file join $out modules.rpt]
set setup [get_property SLACK [get_timing_paths -delay_type max -max_paths 1]]
set hold [get_property SLACK [get_timing_paths -delay_type min -max_paths 1]]
puts "Post-route timing: worst setup slack=$setup ns, worst hold slack=$hold ns"
if {$setup < 0 || $hold < 0} {
    error "Timing closure failed: WNS=$setup ns, WHS=$hold ns"
}
file copy -force $bit [file join $out bx71_linux.bit]
write_hw_platform -fixed -include_bit -force -file [file join $out bx71_linux.xsa]
puts "BX71 Linux PL ($mode) build complete in $out"
