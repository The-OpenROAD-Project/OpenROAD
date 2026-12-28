# repair_timing -pnr_aware is a flag: it takes no value, so one after it is
# refused as a positional argument.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup1.def

source Nangate45/Nangate45.rc
create_clock -period 0.3 clk
set_wire_rc -layer metal3
estimate_parasitics -placement

catch { repair_timing -setup -pnr_aware on } error
puts "value: $error"

repair_timing -setup -pnr_aware
puts "flag: accepted"
