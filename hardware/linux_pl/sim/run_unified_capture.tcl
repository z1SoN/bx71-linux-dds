# 只生成仿真用 FIFO，单独验证 100 MHz 下的真实握手。源文件和产物分开。
# vivado -mode batch -source hardware/linux_pl/sim/run_unified_capture.tcl
set here [file dirname [file normalize [info script]]]
set rtl [file normalize [file join $here .. rtl]]
set out [expr {[llength $argv] ? [file normalize [lindex $argv 0]] : [file normalize [file join $here .. .. .. build unified-capture-sim]]}]
create_project -force capture_test $out -part xc7z020clg400-2
create_ip -name axis_data_fifo -vendor xilinx.com -library ip -version 2.0 -module_name bx71_test_fifo
set fifo [get_ips bx71_test_fifo]
set_property -dict {CONFIG.IS_ACLK_ASYNC 0 CONFIG.FIFO_DEPTH 8192 CONFIG.TDATA_NUM_BYTES 8 CONFIG.HAS_TLAST 0} $fifo
generate_target simulation $fifo
foreach name {bx71_pl_ctrl.v bx71_fabric.v bx71_integrator.v bx71_tone_windows.v bx71_tone_plan.v bx71_halfband.v bx71_pair_packets.v} {
    add_files -norecurse [file join $rtl $name]
}
set_property include_dirs [list $rtl] [current_fileset]
set_property include_dirs [list $rtl] [get_filesets sim_1]
add_files -fileset sim_1 -norecurse [file join $here tb_unified_capture.sv]
set_property top tb_unified_capture [get_filesets sim_1]
set_property xsim.simulate.runtime 210us [get_filesets sim_1]
launch_simulation -mode behavioral
set transcript [file join $out capture_test.sim sim_1 behav xsim simulate.log]
set log [open $transcript r]
set body [read $log]
close $log
if {![string match "*UNIFIED_CAPTURE_PASS*" $body] || [regexp -line {^(Fatal|Error|ERROR):} $body]} {
    error "Capture simulation failed: $transcript"
}
close_sim
close_project
