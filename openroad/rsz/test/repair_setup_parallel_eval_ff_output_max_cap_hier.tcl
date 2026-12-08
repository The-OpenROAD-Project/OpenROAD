# A flip-flop swap may not overload its own output through a feedback that
# leaves its module.  u/ff/Q0 and u/ff/D1 reach the same net through two
# ports of module child, so the hierarchical netlist gives each pin its own
# module net.  MBFF_X1_L allows only 4 fF on Q0 and has a 5 fF larger D1, so
# u/ff may not swap.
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
read_liberty repair_setup_parallel_eval_vt_max_cap.lib
read_verilog repair_setup_parallel_eval_ff_output_max_cap_hier.v
link_design -hier top
initialize_floorplan -die_area {0 0 20 20} -core_area {1 1 19 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name u/ff -origin {3 3} -status PLACED
create_clock -name clk -period 0.20 [get_ports ck]
set_clock_transition 0.01 [get_clocks clk]
set_input_delay -clock clk -max 0.25 [get_ports d]
set_drive -max 0 [get_ports d]
set_load 0.3 [get_ports y]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

proc report_ff { tag } {
  set master [[[[ord::get_db_block] findInst u/ff] getMaster] getName]
  set d0 [expr { 1000 * [get_property [get_pins u/ff/D0] slack_max] }]
  puts [format "%s: %s D0 %.0f ps" $tag $master $d0]
}

report_ff before
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
report_ff after
report_check_types -max_capacitance
