# estimate_parasitics with fixed via instances in cell pin geometry
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_liberty make_parasitics8.lib
read_lef Nangate45/Nangate45.lef
read_lef make_parasitics8.lef
read_def make_parasitics8.def

source Nangate45/Nangate45.rc

set_wire_rc -layer metal3
estimate_parasitics -placement
report_net n1
report_checks -unconstrained -from in -digits 3
