# PARALLEL_EVAL never swaps a register that drives a clock in any mode, even
# when it launches a violating path.  ff/Q0 launches a failing path in mode
# func; in mode div, a generated clock is defined at ff/QN1, or at the port
# ff/QN1 drives through leg B of clock mux ckmux, whose leg A carries clock
# aux_clk or the generated clock's own master, whichever pin on that path is
# the clock's source.  Once the master clock stops at leg B, leg B is
# disabled, case analysis selects leg A, or the generated clock is
# -combinational, the same swap is taken.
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
read_verilog repair_setup_parallel_eval_clock_source.v
link_design top
initialize_floorplan -die_area {0 0 20 20} -core_area {1 1 19 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name ff -origin {3 3} -status PLACED
place_inst -name ckmux -origin {8 3} -status PLACED

set libs {}
foreach lib [get_libs *] {
  lappend libs [get_full_name $lib]
}
set_mode func
create_clock -name clk -period 0.2 [get_ports ck]
set_input_delay -clock clk -max 0 [get_ports {d0 d1}]
set_input_delay -clock clk -min 0.015 [get_ports {d0 d1}]
set_output_delay -clock clk -max 0.23 [get_ports q0]
define_scene scene_func -mode func -liberty $libs
set_mode div
create_clock -name clk -period 0.2 [get_ports ck]
create_clock -name aux_clk -period 0.4 [get_ports aux]
create_generated_clock -name div_clk -source [get_ports ck] -divide_by 2 \
  [get_pins ff/QN1]
define_scene scene_div -mode div -liberty $libs
set_mode func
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
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "QN1 sources div_clk"

# Deleting or adding a clock leaves the clock pins of the mode cached;
# changing the propagation of its clocks finds them again.
proc refresh_clock_pins { } {
  set_propagated_clock [all_clocks]
  unset_propagated_clock [all_clocks]
}

set_mode div
delete_generated_clock [get_clocks div_clk]
create_generated_clock -name div_clk -source [get_ports ck] -divide_by 2 \
  [get_ports qn1]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "port qn1 behind ckmux sources div_clk"

set_mode div
delete_clock [get_clocks aux_clk]
delete_generated_clock [get_clocks div_clk]
create_clock -name clk -period 0.2 [get_ports {ck aux}]
create_generated_clock -name div_clk -master_clock clk \
  -source [get_pins ff/CK] -divide_by 2 [get_ports qn1]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "clk on both ckmux legs, div_clk sourced at ff/CK"

# A source pin after the register still puts it on the source path, which
# starts at the master clock.
set_mode div
delete_generated_clock [get_clocks div_clk]
create_generated_clock -name div_clk -master_clock clk \
  -source [get_pins ckmux/B] -divide_by 2 [get_ports qn1]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "div_clk sourced at ckmux/B"

# A source pin at the clock mux output puts both legs on the source path.
# The master clock also reaches ckmux/A from port aux, so once it stops at
# ckmux/B, or ckmux/B is disabled, the register is off the path.
set_mode div
delete_generated_clock [get_clocks div_clk]
create_generated_clock -name div_clk -master_clock clk \
  -source [get_pins ckmux/Z] -divide_by 2 [get_ports qn1]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "div_clk sourced at ckmux/Z"

set_mode div
set_sense -stop_propagation -clocks [get_clocks clk] [get_pins ckmux/B]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "clk stops at ckmux/B"

replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_mode div
set_sense -positive -clocks [get_clocks clk] [get_pins ckmux/B]
set_disable_timing [get_pins ckmux/B]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "ckmux/B disabled"

replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_mode div
unset_disable_timing [get_pins ckmux/B]
delete_generated_clock [get_clocks div_clk]
create_generated_clock -name div_clk -master_clock clk \
  -source [get_pins ckmux/B] -divide_by 2 [get_ports qn1]
refresh_clock_pins
set_mode func

set_mode div
set_case_analysis 0 [get_ports sel]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "ckmux selects leg A"

# A -combinational generated clock takes no clock-to-output arc, so the
# register on its leg is not on its source path.
replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
set_mode div
unset_case_analysis [get_ports sel]
delete_generated_clock [get_clocks div_clk]
create_generated_clock -name div_clk -combinational -source [get_ports ck] \
  -divide_by 1 [get_ports qn1]
refresh_clock_pins
set_mode func
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff "combinational div_clk sourced at ck"
