# The name of every instance CTS creates inside a module instance starts with
# the path of that module instance.  The clock gate is inside u_gate, so the
# buffers of the gated clock are created there.
source "helpers.tcl"
source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog hier_inst_names.v
link_design -hier top

initialize_floorplan -site FreePDK45_38x28_10R_NP_162NW_34O \
  -die_area {0 0 200 200} -core_area {10 10 190 190}
source Nangate45/Nangate45.tracks

# The registers are spread over the core, and the gate is in a corner.
set block [ord::get_db_block]
set i 0
foreach inst [$block getInsts] {
  if { [$inst getName] == "u_gate/gate" } {
    set x 20
    set y 20
  } else {
    set x [expr { 20 + 16 * ($i % 10) }]
    set y [expr { 40 + 14 * ($i / 10) }]
    incr i
  }
  $inst setLocation [ord::microns_to_dbu $x] [ord::microns_to_dbu $y]
  $inst setPlacementStatus PLACED
}
detailed_placement

source Nangate45/Nangate45.rc
source $layer_rc_file
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk

create_clock -name core -period 5 clk

set before [dict create]
foreach inst [$block getInsts] {
  dict set before [$inst getName] 1
}

# Without sink clustering the gate is not split, so the gated clock gets a
# buffer tree of its own.
clock_tree_synthesis -root_buf CLKBUF_X3 -buf_list CLKBUF_X3

# The dummy loads are inside u_gate.  They are counted as dummy loads, not as
# buffers of the tree.
report_cts

# Count the new instances by module, and those whose name does not start with
# the path of the module instance they are in.
set created [dict create]
set misnamed {}
foreach inst [$block getInsts] {
  set name [$inst getName]
  if { [dict exists $before $name] } {
    continue
  }
  set module [$inst getModule]
  set mod_inst [$module getModInst]
  if { $mod_inst == "NULL" } {
    set path ""
  } else {
    set path "[$mod_inst getHierarchicalName]/"
  }
  dict incr created [$module getName]
  if { $path != "" && [string first $path $name] != 0 } {
    lappend misnamed $name
  }
}
foreach module [lsort [dict keys $created]] {
  puts "$module: [dict get $created $module] new instances"
}
puts "new instances without the path of their module: [llength $misnamed]"
foreach name [lrange [lsort $misnamed] 0 4] {
  puts "  $name"
}
check_axioms

set verilog_file [make_result_file hier_inst_names.v]
write_verilog $verilog_file
diff_files hier_inst_names.vok $verilog_file
