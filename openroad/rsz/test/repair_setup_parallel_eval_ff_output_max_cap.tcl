# A flip-flop swap may not overload an output of the new cell, counting the
# loads it gains from the cell itself and from swaps earlier in the batch.
# MBFF_X1_L allows only 4 fF on Q0 and has a 5 fF larger D1.  ff/Q0 drives
# gg/D1, so ff and gg may not both swap; hh/Q0 drives its own D1, so hh may
# not swap at all.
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
read_verilog repair_setup_parallel_eval_ff_output_max_cap.v
link_design top
initialize_floorplan -die_area {0 0 20 20} -core_area {1 1 19 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name ff -origin {3 3} -status PLACED
place_inst -name gg -origin {6 3} -status PLACED
place_inst -name hh -origin {9 3} -status PLACED
create_clock -name clk -period 0.20 [get_ports ck]
set_clock_transition 0.01 [get_clocks clk]
set_input_delay -clock clk -max 0.28 [get_ports a]
set_input_delay -clock clk -max 0.31 [get_ports b]
set_input_delay -clock clk -max 0.25 [get_ports d]
set_drive -max 0 [get_ports {a b d}]
set_load 0.3 [get_ports y]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
foreach inst {ff gg hh} {
  puts "$inst: [[[[ord::get_db_block] findInst $inst] getMaster] getName]"
}
report_check_types -max_capacitance -violators
