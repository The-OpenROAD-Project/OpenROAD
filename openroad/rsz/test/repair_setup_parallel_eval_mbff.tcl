# Exercise the same bank as a capture target and a launch target.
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
create_clock -name clk -period 0.20 [get_ports ck]
set_input_transition 0.01 [get_ports {d0 d1}]
set_clock_transition 0.01 [get_clocks clk]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
set_load 0.002 [get_ports {q0 qn0 q1 qn1}]

# D1 has 5 ps of hold slack before the swap and violates afterward.
set_input_delay -clock clk -min 0.015 [get_ports {d0 d1}]
set_output_delay -clock clk -min 0 [get_ports {q0 qn0 q1 qn1}]

proc probe { role tight_pin } {
  if { [[[[ord::get_db_block] findInst ff] getMaster] getName] ne "MBFF_X1" } {
    replace_cell [get_cells ff] [get_lib_cells */MBFF_X1]
  }
  # The nominated D0 or Q0 starts at -100 ps. The other bit loses 35-40 ps,
  # more than the 20 ps gain, but only blocks a swap if it becomes the worst.
  set_input_delay -clock clk -max [expr { $role eq "capture" ? 0.250 : 0.020 }] [get_ports d0]
  set_input_delay -clock clk -max [expr { $tight_pin eq "D1" ? 0.270 : 0.170 }] [get_ports d1]
  set_output_delay -clock clk -max [expr { $role eq "launch" ? 0.230 : 0 }] [get_ports q0]
  set_output_delay -clock clk -max 0.0 [get_ports qn0]
  set_output_delay -clock clk -max [expr { $tight_pin eq "Q1" ? 0.270 : 0.170 }] [get_ports q1]
  set_output_delay -clock clk -max [expr { $tight_pin eq "QN1" ? 0.270 : 0.170 }] [get_ports qn1]
  estimate_parasitics -placement
  tee -quiet -variable repair_log {
    repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low -max_iterations 2
  }
  set master [[[[ord::get_db_block] findInst ff] getMaster] getName]
  puts "$role $tight_pin $master"
  foreach name {D0 D1} {
    set pin [get_pins ff/$name]
    set setup [expr { 1000 * [get_property $pin slack_max] }]
    set hold [expr { 1000 * [get_property $pin slack_min] }]
    puts [format "%s setup %.0f ps hold %.0f ps" $name $setup $hold]
  }
  foreach name {q0 q1 qn1} {
    set setup [get_property [get_ports $name] slack_max]
    puts [format "%s setup %.0f ps" $name [expr { 1000 * $setup }]]
  }
}
probe capture none
probe launch none
probe capture Q1
probe launch QN1
probe launch D1

# QN0 feeds both D0 and an external port. The loop loses 10 ps at launch
# and gains 20 ps at capture; its actual setup slack improves by 10 ps.
set ff [[ord::get_db_block] findInst ff]
set d0 [$ff findITerm D0]
$d0 disconnect
$d0 connect [[$ff findITerm QN0] getNet]
create_clock -name clk -period 0.080 [get_ports ck]
set_input_delay -clock clk -max 0 [get_ports d1]
set_input_delay -clock clk -min 0.015 [get_ports d1]
set_output_delay -clock clk -max 0 [get_ports {q0 qn0 q1 qn1}]
estimate_parasitics -placement
set pin [get_pins ff/D0]
puts [format "feedback setup before %.0f ps" [expr { 1000 * [get_property $pin slack_max] }]]
tee -quiet -variable repair_log {
  repair_timing -setup -phases PARALLEL_EVAL -sequence vt_swap -effort low -max_iterations 2
}
puts [format "feedback %s setup after %.0f ps" [[$ff getMaster] getName] \
  [expr { 1000 * [get_property $pin slack_max] }]]
