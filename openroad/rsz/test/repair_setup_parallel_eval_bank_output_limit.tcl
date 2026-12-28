# A bank size-up may not overload an output of the new bank.  MBFF_X1_L is a
# larger bank of the same VT that launches q0 20 ps earlier, but its Q0 allows
# only 3 fF and has slower transitions.  q0 first loads it with 5 fF; at 2 fF
# the swap is taken, unless a 13 ps data-path slew limit of clk binds.  Under
# a 12 ps rise-only limit, a 1 fF rise load takes the swap and a 2 fF one
# does not, whatever the fall load.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
# VT categories are discovered from the buffer masters; a buffer without an
# implant forms none, so two buffers get one each.
set svt [odb::dbTechLayer_create [ord::get_db_tech] MBFF_SVT IMPLANT]
odb::dbBox_create [[ord::get_db] findMaster BUF_X1] $svt 0 0 100 100
set lvt [odb::dbTechLayer_create [ord::get_db_tech] MBFF_LVT IMPLANT]
odb::dbBox_create [[ord::get_db] findMaster BUF_X2] $lvt 0 0 100 100
read_lef repair_setup_parallel_eval_bank_output_limit.lef
read_liberty Nangate45/Nangate45_typ.lib
read_liberty repair_setup_parallel_eval_bank_output_limit.lib
read_verilog repair_setup_parallel_eval_mbff.v
link_design top
initialize_floorplan -die_area {0 0 20 20} -core_area {1 1 19 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name ff -origin {3 3} -status PLACED
create_clock -name clk -period 0.080 [get_ports ck]
set_clock_transition 0.01 [get_clocks clk]
set_input_delay -clock clk -max 0 [get_ports {d0 d1}]
set_output_delay -clock clk -max 0.110 [get_ports q0]
set_load 5 [get_ports q0]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

proc report_ff { tag } {
  set master [[[[ord::get_db_block] findInst ff] getMaster] getName]
  set q0 [expr { 1000 * [get_property [get_ports q0] slack_max] }]
  puts [format "%s: %s q0 %.0f ps" $tag $master $q0]
}

report_ff before
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence sizeup -effort low \
    -max_iterations 2
}
report_ff after
report_check_types -max_capacitance

set_load 2 [get_ports q0]
estimate_parasitics -placement
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence sizeup -effort low \
    -max_iterations 2
}
report_ff "2 fF"

replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_max_transition 0.013 -data_path [get_clocks clk]
estimate_parasitics -placement
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence sizeup -effort low \
    -max_iterations 2
}
report_ff "2 fF, 13 ps clk data-path slew limit"
report_check_types -max_slew -digits 4

# The rise and fall loads are checked apart: under a rise-only slew limit,
# only the rise load binds the swap.
set_max_transition 1 -data_path [get_clocks clk]
set_max_transition 0.012 -rise -data_path [get_clocks clk]
set_load -rise 1 [get_ports q0]
set_load -fall 2 [get_ports q0]
estimate_parasitics -placement
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence sizeup -effort low \
    -max_iterations 2
}
report_ff "1 fF rise, 2 fF fall, 12 ps rise-only limit"
report_check_types -max_slew -digits 4

replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_load -rise 2 [get_ports q0]
set_load -fall 1 [get_ports q0]
estimate_parasitics -placement
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence sizeup -effort low \
    -max_iterations 2
}
report_ff "2 fF rise, 1 fF fall, 12 ps rise-only limit"
report_check_types -max_slew -digits 4
