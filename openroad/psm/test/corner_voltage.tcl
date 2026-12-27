# Without a user voltage, each corner takes the supply of its own liberty
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def Nangate45_data/gcd.def
read_liberty Nangate45/Nangate45_slow.lib
read_liberty Nangate45/Nangate45_fast.lib
define_scene min -liberty Nangate45/Nangate45_fast.lib
define_scene max -liberty Nangate45/Nangate45_slow.lib
read_sdc Nangate45_data/gcd.sdc

source Nangate45_data/Nangate45_corners.rc

# Voltage of the first source in the exported network
proc supply_voltage { corner } {
  analyze_power_grid -net VDD -corner $corner
  set spice_file [make_result_file corner_voltage_$corner.sp]
  write_pg_spice -net VDD -corner $corner $spice_file
  set stream [open $spice_file r]
  set voltage ""
  while { [gets $stream line] >= 0 } {
    if { [string match "V*" $line] } {
      set voltage [lindex $line end]
      break
    }
  }
  close $stream
  return $voltage
}

check "fast corner supply" { supply_voltage min } 1.250000
check "slow corner supply" { supply_voltage max } 0.950000

exit_summary
