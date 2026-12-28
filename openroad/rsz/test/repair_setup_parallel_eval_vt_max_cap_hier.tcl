# Two capture VT swaps on loads of one driver are ordered across modules of a
# hierarchical netlist, where each module gives the driver's net a name of its
# own.  u/ff and v/ff fail at D0, which drv drives in both; each
# MBFF_X1_L adds 3 fF to drv, which has room for one of them.  Neither swap
# alone improves WNS, as each slows the other D0, until u/ff/D0 gets 20 ps
# more room; then v/ff alone is swapped.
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
read_verilog repair_setup_parallel_eval_vt_max_cap_hier.v
link_design -hier top
initialize_floorplan -die_area {0 0 20 20} -core_area {1 1 19 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name u/ff -origin {3 3} -status PLACED
place_inst -name v/ff -origin {6 3} -status PLACED
place_inst -name drv -origin {3 5} -status PLACED
set_dont_touch drv
create_clock -name clk -period 0.20 [get_ports ck]
set_input_delay -clock clk -max 0.25 [get_ports s]
set_input_delay -clock clk -max 0 [get_ports {a b}]
set_max_capacitance 7 [current_design]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
foreach inst {u/ff v/ff} {
  puts "$inst: [[[[ord::get_db_block] findInst $inst] getMaster] getName]"
}
report_net -digits 2 shared

set_max_delay 0.220 -from [get_ports s] -to [get_pins u/ff/D0]
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2
}
foreach inst {u/ff v/ff} {
  puts "$inst: [[[[ord::get_db_block] findInst $inst] getMaster] getName]"
}
report_net -digits 2 shared
