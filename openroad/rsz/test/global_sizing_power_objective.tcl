# -power_objective total (default) vs -power_objective leakage on gcd_nangate45.
# Also verifies that invalid objectives are rejected and that reset clears the
# property.
source "helpers.tcl"

proc cell_refs { } {
  set refs {}
  foreach inst [get_cells *] {
    dict set refs [get_full_name $inst] [get_property $inst ref_name]
  }
  return $refs
}

proc count_diffs { refs_a refs_b } {
  set count 0
  dict for {name ref} $refs_a {
    if { [dict get $refs_b $name] ne $ref } {
      incr count
    }
  }
  return $count
}

proc restore_input { input_refs } {
  dict for {name ref} $input_refs {
    set inst [get_cells $name]
    if { [get_property $inst ref_name] ne $ref } {
      replace_cell $inst NangateOpenCellLibrary/$ref
    }
  }
  estimate_parasitics -placement
}

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def gcd_nangate45_placed.def
read_sdc gcd_nangate45.sdc
create_clock [get_ports clk] -name core_clock -period 0.3

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

set_thread_count 1

set input_refs [cell_refs]

puts "=== leakage objective ==="
set_global_sizing_config -power_objective leakage
report_global_sizing_config
repair_timing -setup -phases GLOBAL_SIZING
set leakage_refs [cell_refs]

puts "=== total objective (default) ==="
restore_input $input_refs
reset_global_sizing_config
report_global_sizing_config
repair_timing -setup -phases GLOBAL_SIZING
set diffs [count_diffs $leakage_refs [cell_refs]]
if { $diffs == 0 } {
  error "-power_objective total gave the leakage objective's netlist"
}
puts "$diffs instance(s) differ from the leakage objective's result."

puts "=== an unknown objective is rejected ==="
if { ![catch { set_global_sizing_config -power_objective dynamic }] } {
  error "-power_objective dynamic was accepted"
}

puts "=== reset clears -power_objective ==="
set_global_sizing_config -power_objective leakage
reset_global_sizing_config -power_objective
report_global_sizing_config
