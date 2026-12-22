# By default (-size_registers false), global sizing keeps every register
# untouched. Setting -size_registers 1 allows sequential cells to be resized.
source "helpers.tcl"

proc register_refs { } {
  set refs {}
  foreach inst [all_registers -cells] {
    dict set refs [get_full_name $inst] [get_property $inst ref_name]
  }
  return $refs
}

proc changed_registers { before_refs } {
  set changed {}
  dict for {inst_name before_ref} $before_refs {
    set after_ref [get_property [get_cells $inst_name] ref_name]
    if { $before_ref ne $after_ref } {
      lappend changed "$inst_name:$before_ref->$after_ref"
    }
  }
  return $changed
}

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup_dont_touch_sizeup.def
create_clock -period 0.35 clk
set_load 1.0 [all_outputs]

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

set_thread_count 1

set before_refs [register_refs]
puts "Registers: [dict size $before_refs]"

puts "=== default (-size_registers false): no register changes cell ==="
report_global_sizing_config
repair_timing -setup -phases GLOBAL_SIZING
set changed [changed_registers $before_refs]
if { [llength $changed] != 0 } {
  error "registers resized with default -size_registers false: [join $changed {, }]"
}
puts "All [dict size $before_refs] registers kept their cells."

puts "=== -size_registers 1: registers are sized ==="
set_global_sizing_config -size_registers 1
report_global_sizing_config
repair_timing -setup -phases GLOBAL_SIZING
set changed [changed_registers $before_refs]
if { [llength $changed] == 0 } {
  error "no register changed with -size_registers 1; the check above is vacuous"
}
puts "[llength $changed] register(s) changed cell: [join $changed {, }]"

puts "=== reset clears -size_registers ==="
reset_global_sizing_config -size_registers
report_global_sizing_config
