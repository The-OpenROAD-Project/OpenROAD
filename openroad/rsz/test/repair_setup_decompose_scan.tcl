# Decomposition keeps a gate whose pin is a scan chain's START or STOP.
# The DEF chain starts at u_oai/ZN; u_aoi is still decomposed.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup_decompose_scan.def

create_clock -name clk -period 0.20 [get_ports clk]
set_input_delay -clock clk 0.02 [get_ports {in_crit in1 in2 in3 in4 in5 in6 in7 in8 in9 in10}]

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

report_worst_slack -max -digits 3
repair_timing -setup -phases DECOMPOSE

# The written DEF still starts the chain at u_oai/ZN.
set def_file [make_result_file repair_setup_decompose_scan.def]
write_def $def_file
set fd [open $def_file r]
foreach line [split [read $fd] "\n"] {
  if { [regexp {^\s*\+ (START|STOP) } $line] } {
    puts [string trim $line]
  }
}
close $fd

set block [ord::get_db_block]
set dg_entries {}
foreach inst [$block getInsts] {
  set name [$inst getName]
  if { [string match "*_dg*" $name] } {
    lappend dg_entries "$name [[$inst getMaster] getName]"
  }
}
foreach entry [lsort $dg_entries] {
  puts $entry
}
