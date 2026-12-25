# A clock gate in the top module drives registers in the top module and in the
# module instance u_regs.  The gate is cloned, and a clone gets sinks from
# both modules.  Every sink of a clone is on the hierarchical net of the clone
# in its module, whichever order the sinks are moved in.
source "helpers.tcl"
source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog hier_clone_sinks.v
link_design -hier top

initialize_floorplan -site FreePDK45_38x28_10R_NP_162NW_34O \
  -die_area {0 0 200 200} -core_area {10 10 190 190}
source Nangate45/Nangate45.tracks

# The registers of the two modules alternate over the core, so that a cluster
# of sinks has registers of both.
set block [ord::get_db_block]
set i 0
foreach inst [$block getInsts] {
  if { [$inst getName] == "gate" } {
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

clock_tree_synthesis -root_buf CLKBUF_X3 -buf_list CLKBUF_X3 \
  -sink_clustering_enable

# Count the clones of the gate, and those that drive both modules.
set clones 0
set mixed 0
foreach inst [$block getInsts] {
  if { [[$inst getMaster] getName] != "CLKGATE_X1" } {
    continue
  }
  incr clones
  set modules [dict create]
  foreach iterm [[[$inst findITerm GCK] getNet] getITerms] {
    if { [$iterm isInputSignal] } {
      dict set modules [[[$iterm getInst] getModule] getName] 1
    }
  }
  if { [dict size $modules] > 1 } {
    incr mixed
  }
}
puts "clock gates after cloning: $clones"
puts "clock gates with sinks in both modules: $mixed"
check_axioms

set verilog_file [make_result_file hier_clone_sinks.v]
write_verilog $verilog_file
diff_files hier_clone_sinks.vok $verilog_file
