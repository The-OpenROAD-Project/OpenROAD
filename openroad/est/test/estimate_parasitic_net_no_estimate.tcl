# estimate_parasitic_net before estimate_parasitics is an error, not a crash.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_liberty Nangate45/Nangate45_typ.lib
read_def reg3.def

catch { est::estimate_parasitic_net [get_nets r1q] } error
puts $error
