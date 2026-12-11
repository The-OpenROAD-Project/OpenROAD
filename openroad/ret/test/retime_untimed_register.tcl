# A false path from rx, ry and rz leaves their outputs without an arrival in
# STA.  They are three of the five registers on the graph, and the launch
# time of a new register is read from the other two: r1 still slides across
# three inverters, as in retime_basic.
source "helpers.tcl"
source "ret_report.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog retime_untimed_register.v
link_design top
create_clock -period 0.13 clk
set_false_path -from [get_cells {rx ry rz}]

report_worst_slack -max -digits 4
retime
report_worst_slack -max -digits 4

report_new_cells
