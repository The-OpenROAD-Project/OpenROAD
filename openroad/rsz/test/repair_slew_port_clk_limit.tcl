# repair_design buffers a long wire to an output port whose only slew
# limit is a clock -data_path limit
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_slew_port_limit.def

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

create_clock -name clk -period 1
set_input_delay 0 -clock clk [get_ports in1]
set_output_delay 0 -clock clk [get_ports out1]
set_max_transition 0.1 -data_path [get_clocks clk]
report_check_types -max_slew -violators
repair_design
puts "Found [sta::max_slew_violation_count] slew violations"
