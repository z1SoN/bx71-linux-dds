# BX71-7020 V3 HDMI TMDS pin constraints
# Verified directly from build/vendor/BX71-V3-SCH-240806.pdf:
#   - Page 5 (FPGA_Config.SchDoc): VCCIO34 is powered by VCC3P3 via FB6 (3.3V Bank 34)
#   - Page 6 (HDMI.SchDoc): Direct TMDS pairs with 49.9R pull-ups to 3.3V -> TMDS_33
#   - Page 10 (xc7z020_PL.SchDoc, U1B Bank 34):
#       DVI_CLK_P = N18 (IO_L13P_T2_MRCC_34), DVI_CLK_N = P19 (IO_L13N_T2_MRCC_34)
#       DVI_TX0_P = V20 (IO_L16P_T2_34),      DVI_TX0_N = W20 (IO_L16N_T2_34)
#       DVI_TX1_P = T20 (IO_L15P_T2_DQS_34),  DVI_TX1_N = U20 (IO_L15N_T2_DQS_34)
#       DVI_TX2_P = N20 (IO_L14P_T2_SRCC_34), DVI_TX2_N = P20 (IO_L14N_T2_SRCC_34)

set_property -dict {PACKAGE_PIN N18 IOSTANDARD TMDS_33} [get_ports tmds_clk_p]
set_property -dict {PACKAGE_PIN P19 IOSTANDARD TMDS_33} [get_ports tmds_clk_n]

set_property -dict {PACKAGE_PIN V20 IOSTANDARD TMDS_33} [get_ports {tmds_data_p[0]}]
set_property -dict {PACKAGE_PIN W20 IOSTANDARD TMDS_33} [get_ports {tmds_data_n[0]}]

set_property -dict {PACKAGE_PIN T20 IOSTANDARD TMDS_33} [get_ports {tmds_data_p[1]}]
set_property -dict {PACKAGE_PIN U20 IOSTANDARD TMDS_33} [get_ports {tmds_data_n[1]}]

set_property -dict {PACKAGE_PIN N20 IOSTANDARD TMDS_33} [get_ports {tmds_data_p[2]}]
set_property -dict {PACKAGE_PIN P20 IOSTANDARD TMDS_33} [get_ports {tmds_data_n[2]}]

# Asynchronous control/status crossings between AXI 100 MHz, HDMI 74.25 MHz, and DDS 50 MHz domains
set_false_path -from [get_pins -hier -filter {NAME =~ *bx71_pl_ctrl*/hdmi_test_pat_en_reg/C}]
set_false_path -to   [get_pins -hier -filter {NAME =~ *bx71_pl_ctrl*/hdmi_locked_sync_reg[0]/D}]
set_false_path -to   [get_pins -hier -filter {NAME =~ *bx71_pl_ctrl*/cap_busy_sync_reg[0]/D}]
set_false_path -to   [get_pins -hier -filter {NAME =~ *bx71_pl_ctrl*/cap_done_sync_reg[0]/D}]
set_false_path -to   [get_pins -hier -filter {NAME =~ *dds_wave_capture*/start_sync_reg[0]/D}]
set_false_path -from [get_pins -hier -filter {NAME =~ *bx71_pl_ctrl*/dds_*_reg*/C}] -to [get_clocks clk_fpga_1]
set_false_path -from [get_pins -hier -filter {NAME =~ *bx71_pl_ctrl*/cap_len_reg*/C}] -to [get_clocks clk_fpga_1]
set_false_path -to   [get_pins -hier -filter {NAME =~ *rgb2dvi_tx*/rst_sync_reg[0]/PRE}]
