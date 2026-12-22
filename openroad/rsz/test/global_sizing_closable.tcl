# Global sizing on repair_setup2 with a relaxed 0.34 ns clock where sizing
# alone can close timing and then transition to power recovery.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup2.def
read_sdc repair_setup2.sdc

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

create_clock [get_ports clk] -period 0.34
set_input_delay -clock clk 0.02 [get_ports a1]
set_input_delay -clock clk 0.02 [get_ports a2]
set_input_delay -clock clk 0.02 [get_ports a3]
set_output_delay -clock clk 0.02 [get_ports y1]
set_output_delay -clock clk 0.02 [get_ports y2]

set_thread_count 1
set_global_sizing_config -max_iterations 40
repair_timing -setup -phases GLOBAL_SIZING
report_worst_slack -max -digits 3

puts "=== ERC after global sizing ==="
report_check_types -max_slew -max_capacitance -violators
