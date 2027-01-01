# set_parasitics_src alone does not satisfy the estimate_parasitics precondition.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_liberty Nangate45/Nangate45_typ.lib
read_def reg3.def

est::set_parasitics_src placement
catch { est::estimate_parasitic_net [get_nets r1q] } error
puts $error
