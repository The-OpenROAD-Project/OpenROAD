# Gate cloning in a hierarchical design where the moved loads are in two
# modules. b0 is in the top module and drives registers in the top module
# and inside u1. The first load that moves into u1 gives the net of the clone
# a hierarchical net in the top module. The top-level loads that move after
# it have to be on that net too.
source "helpers.tcl"
source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_slow.lib
read_liberty Nangate45/Nangate45_fast.lib
define_scene fast -liberty Nangate45/Nangate45_fast.lib
define_scene slow -liberty Nangate45/Nangate45_slow.lib
set_scene fast
read_lef Nangate45/Nangate45.lef
read_verilog clone_hier_mixed.v
link_design reg1 -hier

# Load the placed fixture to keep this test independent of floorplan and placement.
read_def -floorplan_initialize clone_hier_mixed.def

create_clock -period 0.3 clk

source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

report_worst_slack -max

# Run only gate cloning so that b0 is cloned in the top module
repair_timing -setup -sequence clone -skip_last_gasp

report_worst_slack -max

# Print the flat net and the hierarchical net of each load of b0.
set block [ord::get_db_block]
foreach load {
  z1/D z2/D z3/D z4/D u1/u1/A u1/r3/D u1/r4/D u1/r5/D u1/r6/D u1/r7/D
  u1/r8/D u1/r9/D u1/r10/D u1/r11/D u1/r12/D
} {
  set iterm [$block findITerm $load]
  set mod_net [$iterm getModNet]
  set mod_name [expr { $mod_net eq "NULL" ? "none" : [$mod_net getName] }]
  puts "$load flat: [[$iterm getNet] getName] mod: $mod_name"
}

set verilog_file [make_result_file clone_hier_mixed_out.v]
write_verilog $verilog_file
diff_files $verilog_file clone_hier_mixed_out.vok

sta::check_axioms
