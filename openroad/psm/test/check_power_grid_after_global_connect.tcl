# Check that check_power_grid invalidates its cached result after global_connect
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_lef Nangate45_data/fakeram45_64x32.lef

read_liberty Nangate45/Nangate45_typ.lib
read_liberty Nangate45/fakeram45_64x32.lib

read_def Nangate45_data/check_power_grid_ok_disconnected.def
check_power_grid -net VDD -dont_require_terminals

add_global_connection -net VDD -pin_pattern {^VDD$} -power
global_connect
catch { check_power_grid -net VDD -dont_require_terminals } err
puts $err
