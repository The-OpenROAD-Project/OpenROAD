# The clock gate is inside u_gate, and the net it drives is also an output
# port of the design.  After CTS the port is still driven by the gate through
# the port of u_gate.
source "helpers.tcl"
source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog hier_clock_out_port.v
link_design -hier top

initialize_floorplan -site FreePDK45_38x28_10R_NP_162NW_34O \
  -die_area {0 0 120 120} -core_area {10 10 110 110}
source Nangate45/Nangate45.tracks

# The registers are spread over the core, and the gate is in a corner.
set block [ord::get_db_block]
set i 0
foreach inst [$block getInsts] {
  if { [$inst getName] == "u_gate/gate" } {
    set x 20
    set y 20
  } else {
    set x [expr { 20 + 14 * ($i % 6) }]
    set y [expr { 40 + 14 * ($i / 6) }]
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

clock_tree_synthesis -root_buf CLKBUF_X3 -buf_list CLKBUF_X3

# The net of the port has the gate as its driver, and a hierarchical net in
# the top module that reaches it through the port of u_gate.
set port [$block findBTerm gclk_o]
set net [$port getNet]
puts "net of gclk_o: [$net getName]"
puts "driver: [[$net getFirstOutput] getName]"
set mod_net [$port getModNet]
foreach mod_iterm [$mod_net getModITerms] {
  set mod_inst [$mod_iterm getParent]
  puts "module pin on the net of gclk_o: [$mod_inst getName]/[$mod_iterm getName]"
}
check_axioms

set verilog_file [make_result_file hier_clock_out_port.v]
write_verilog $verilog_file
diff_files hier_clock_out_port.vok $verilog_file
