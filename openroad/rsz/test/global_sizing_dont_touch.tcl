# Don't-touch instances must not be changed by GLOBAL_SIZING.
# Part 1 marks every instance don't-touch and checks that nothing changes.
# Part 2 marks only a few and checks that they hold while other instances still
# change, so Part 1 cannot pass just because nothing could move.
source "helpers.tcl"

proc instance_refs { } {
  set refs {}
  foreach inst [get_cells *] {
    dict set refs [get_full_name $inst] [get_property $inst ref_name]
  }
  return $refs
}

proc check_pinned { before_refs pinned stage } {
  set changed {}
  dict for {name before} $before_refs {
    set after [get_property [get_cells $name] ref_name]
    if { $before ne $after } {
      if { [lsearch -exact $pinned $name] != -1 } {
        error "DONT-TOUCH VIOLATED after $stage: $name:$before->$after"
      }
      lappend changed "$name:$before->$after"
    }
  }
  puts "$stage: all [llength $pinned] don't-touch instances held."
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

set all_refs [instance_refs]
set all_insts [dict keys $all_refs]

# Part 1: every instance pinned -> netlist must be unchanged.
foreach inst $all_insts {
  set_dont_touch $inst
}
puts "Part 1: pinned [llength $all_insts] instances (all)."
repair_timing -setup -phases GLOBAL_SIZING
check_pinned $all_refs $all_insts "all pinned"
puts "Part 1 PASSED: netlist unchanged."

# Part 2: pin only the buffers; the rest of the design must still move.
foreach inst $all_insts {
  unset_dont_touch $inst
}
set pinned {u2 u3 u4}
foreach inst $pinned {
  set_dont_touch $inst
}
puts "Part 2: pinned [llength $pinned] of [llength $all_insts] instances ($pinned)."

set before_refs [instance_refs]
repair_timing -setup -phases GLOBAL_SIZING
set changed [check_pinned $before_refs $pinned "partial pin"]
if { [llength $changed] == 0 } {
  error "Part 2 is vacuous: nothing moved even though 11 instances were free"
}
puts "Part 2 PASSED: [llength $changed] unpinned instance(s) moved while\
 [llength $pinned] pinned instances held."
