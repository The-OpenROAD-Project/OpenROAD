# A flip-flop swap that improves its own path is kept while the cell's worst
# point stays put, unless its other failing points lose more.  D0 is the
# worst point at -180 ps; its port drives it with no resistance and
# MBFF_X1_L has the same D0 capacitance and setup time, so no swap moves it.
# The swap launches Q0 20 ps earlier, which repairs the q0 path's TNS and,
# under -path_group, the only path of focus.  Once D1 fails too, its 40 ps
# longer setup time costs more than q0 gains, and the swap is not taken.
# Under a 15 ps setup margin, q0 at +5 ps still fails, and the swap lifts it.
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
read_liberty repair_setup_parallel_eval_ff_target_gain.lib
read_verilog repair_setup_parallel_eval_mbff.v
link_design top
initialize_floorplan -die_area {0 0 20 20} -core_area {1 1 19 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name ff -origin {3 3} -status PLACED
create_clock -name clk -period 0.2 [get_ports ck]
set_input_delay -clock clk -max 0.33 [get_ports d0]
set_drive -max 0 [get_ports d0]
set_output_delay -clock clk -max 0.21 [get_ports q0]
group_path -name focus -to [get_ports q0]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

proc report_ff { tag } {
  set master [[[[ord::get_db_block] findInst ff] getMaster] getName]
  set d0 [expr { 1000 * [get_property [get_pins ff/D0] slack_max] }]
  set d1 [expr { 1000 * [get_property [get_pins ff/D1] slack_max] }]
  set q0 [expr { 1000 * [get_property [get_ports q0] slack_max] }]
  puts [format "%s: %s D0 %.0f ps D1 %.0f ps q0 %.0f ps" $tag $master $d0 \
    $d1 $q0]
}

report_ff before
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "all paths"

replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
estimate_parasitics -placement
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2 -path_group focus
}
report_ff "path group focus"

replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_input_delay -clock clk -max 0.21 [get_ports d1]
estimate_parasitics -placement
report_ff "D1 fails"
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "D1 fails, after"

replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_input_delay -clock clk -max 0 [get_ports d1]
set_output_delay -clock clk -max 0.125 [get_ports q0]
estimate_parasitics -placement
report_ff "15 ps margin"
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2 -path_group focus -setup_margin 0.015
}
report_ff "15 ps margin, after"
