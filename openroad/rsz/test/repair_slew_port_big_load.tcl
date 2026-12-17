# repair_design finishes, without RSZ-0090, when an output port's external
# load is too large for any buffer to meet the design's slew limit
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_slew_port_limit.def

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

set_load 1000 [get_ports out1]
set_max_transition 0.1 [current_design]
repair_design
puts "repair_design finished"
report_check_types -max_slew -violators
