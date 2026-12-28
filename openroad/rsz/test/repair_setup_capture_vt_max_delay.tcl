# PARALLEL_EVAL VT-swaps a capture flip-flop whose failing endpoint is
# constrained by set_max_delay: the exception keeps the flip-flop's setup
# time in its required time.  ff/D0 fails by 10 ps against a 200 ps
# set_max_delay, and MBFF_X1_L's 20 ps shorter setup time closes it, also
# when the exception ignores clock latency.  The repair focuses on the ff/D0
# path group, so only the flip-flop swap can close it.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
# VT categories are discovered from the buffer masters; a buffer without an
# implant forms none, so two buffers get one each.
set svt [odb::dbTechLayer_create [ord::get_db_tech] MBFF_SVT IMPLANT]
odb::dbBox_create [[ord::get_db] findMaster BUF_X1] $svt 0 0 100 100
set lvt [odb::dbTechLayer_create [ord::get_db_tech] MBFF_LVT IMPLANT]
odb::dbBox_create [[ord::get_db] findMaster BUF_X2] $lvt 0 0 100 100
read_lef repair_setup_parallel_eval_mbff.lef
read_liberty Nangate45/Nangate45_typ.lib
read_liberty repair_setup_parallel_eval_mbff.lib
read_verilog repair_setup_parallel_eval_mbff.v
link_design top
initialize_floorplan -die_area {0 0 20 20} -core_area {1 1 19 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name ff -origin {3 3} -status PLACED
create_clock -name clk -period 0.2 [get_ports ck]
set_input_delay -clock clk -max 0.16 [get_ports d0]
set_drive -max 0 [get_ports d0]
set_max_delay -from [get_ports d0] -to [get_pins ff/D0] 0.20
group_path -name capture -to [get_pins ff/D0]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

proc report_ff { tag } {
  set master [[[[ord::get_db_block] findInst ff] getMaster] getName]
  set d0 [expr { 1000 * [get_property [get_pins ff/D0] slack_max] }]
  puts [format "%s: %s D0 %.0f ps" $tag $master $d0]
}

report_ff before
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2 -path_group capture
}
report_ff after

# The same end with -ignore_clock_latency keeps the setup time in its
# required time, so the swap still closes it.
replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_max_delay -ignore_clock_latency -from [get_ports d0] -to [get_pins ff/D0] \
  0.20
report_ff "ignore_clock_latency before"
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2 -path_group capture
}
report_ff "ignore_clock_latency after"
