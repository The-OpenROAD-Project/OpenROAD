# Two VT swaps in one batch may not overload a driver they both load.  ff and
# gg fail at D0 and share drv on D1; each MBFF_X1_L adds 5 fF to drv, which
# with its 7.7 fF of wire has room for one of them under the 16 fF limit.
# The first swap drops the wire from the shared net's parasitics, which the
# second swap's check estimates again.  The repair focuses on the D0 path
# group, so only the flip-flop swaps can repair it.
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
read_verilog repair_setup_parallel_eval_vt_max_cap.v
link_design top
initialize_floorplan -die_area {0 0 120 20} -core_area {1 1 119 19} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
place_inst -name ff -origin {3 3} -status PLACED
place_inst -name gg -origin {103 3} -status PLACED
place_inst -name drv -origin {3 5} -status PLACED
create_clock -name clk -period 0.20 [get_ports ck]
set_input_delay -clock clk -max 0.25 [get_ports {a b}]
set_input_delay -clock clk -max 0 [get_ports s]
set_max_capacitance 16 [current_design]
group_path -name capture -to [get_pins {ff/D0 gg/D0}]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low \
    -max_iterations 2 -path_group capture
}
foreach inst {ff gg} {
  puts "$inst: [[[[ord::get_db_block] findInst $inst] getMaster] getName]"
}
report_check_types -max_capacitance
