# set_pdnsim_inst_power replaces the computed power of an instance
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_liberty Nangate45/Nangate45_typ.lib
read_def inst_power_override.def
create_clock -period 1 [get_ports clk]
set_pdnsim_net_voltage -net VDD -voltage 1.1

# Total current drawn from VDD in the exported network
proc sink_current { } {
  analyze_power_grid -net VDD
  set spice_file [make_result_file inst_power_override.sp]
  write_pg_spice -net VDD $spice_file
  set stream [open $spice_file r]
  set total 0.0
  while { [gets $stream line] >= 0 } {
    if { [string match "I*" $line] } {
      set total [expr { $total + [lindex $line end] }]
    }
  }
  close $stream
  return $total
}

check "computed power draws current" { expr { [sink_current] > 0 } } 1

set_pdnsim_inst_power -inst u0 -power 0
check "0 W override draws no current" { sink_current } 0.0

set_pdnsim_inst_power -inst u0 -power 1.1e-3
check "1.1 mW override draws 1 mA" { format %.3e [sink_current] } 1.000e-03

exit_summary
