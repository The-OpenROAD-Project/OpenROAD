# A clock gate inside the module instance u_gate drives a macro and registers.
# CTS gives the registers a tree of their own behind one more buffer.  That
# buffer and the nets of both trees belong to u_gate, like the other buffers of
# the gated clock, so their names start with the path of u_gate.
source "helpers.tcl"
source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_liberty array_tile_ins_delay.lib
read_lef Nangate45/Nangate45.lef
read_lef array_tile_ins_delay.lef
read_verilog hier_macro_regs.v
link_design -hier top

initialize_floorplan -site FreePDK45_38x28_10R_NP_162NW_34O \
  -die_area {0 0 600 600} -core_area {10 10 590 590}
source Nangate45/Nangate45.tracks

# The registers are spread over a part of the core, the gate is in a corner
# and the macro is in the middle.
set block [ord::get_db_block]
set i 0
foreach inst [$block getInsts] {
  if { [$inst getName] == "u_gate/gate" } {
    set x 20
    set y 20
  } elseif { [$inst getName] == "m0" } {
    set x 250
    set y 250
  } else {
    set x [expr { 20 + 16 * ($i % 10) }]
    set y [expr { 40 + 14 * ($i / 10) }]
    incr i
  }
  $inst setLocation [ord::microns_to_dbu $x] [ord::microns_to_dbu $y]
  $inst setPlacementStatus PLACED
}
[$block findInst m0] setPlacementStatus FIRM
detailed_placement

source Nangate45/Nangate45.rc
source $layer_rc_file
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk

create_clock -name core -period 5 clk

set insts_before [dict create]
foreach inst [$block getInsts] {
  dict set insts_before [$inst getName] 1
}
set nets_before [dict create]
foreach net [$block getNets] {
  dict set nets_before [$net getName] 1
}

# Without sink clustering the gate is not split, so the gated clock gets a
# buffer tree of its own.
clock_tree_synthesis -root_buf CLKBUF_X3 -buf_list CLKBUF_X3

# Count the new instances by module, and those whose name does not start with
# the path of the module instance they are in.
set created [dict create]
set misnamed {}
foreach inst [$block getInsts] {
  set name [$inst getName]
  if { [dict exists $insts_before $name] } {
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

# The name of a new net that has all its pins in one module instance starts
# with the path of that module instance.
set inside 0
set misnamed {}
foreach net [$block getNets] {
  set name [$net getName]
  if { [dict exists $nets_before $name] } {
    continue
  }
  set paths [dict create]
  foreach iterm [$net getITerms] {
    set mod_inst [[[$iterm getInst] getModule] getModInst]
    if { $mod_inst == "NULL" } {
      dict set paths "" 1
    } else {
      dict set paths "[$mod_inst getHierarchicalName]/" 1
    }
  }
  set path [lindex [dict keys $paths] 0]
  if { [dict size $paths] != 1 || $path == "" } {
    continue
  }
  incr inside
  if { [string first $path $name] != 0 } {
    lappend misnamed $name
  }
}
puts "new nets inside one module instance: $inside"
puts "of these, without the path of the module instance: [llength $misnamed]"
foreach name [lrange [lsort $misnamed] 0 4] {
  puts "  $name"
}
check_axioms

set verilog_file [make_result_file hier_macro_regs.v]
write_verilog $verilog_file
diff_files hier_macro_regs.vok $verilog_file
