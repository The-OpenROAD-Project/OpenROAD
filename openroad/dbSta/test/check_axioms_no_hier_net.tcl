# check_axioms raises an error when a net with no hierarchical net has pins in
# different modules.  The hierarchical netlist has no port for such a net, so
# the pin in the other module is not connected there.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog check_axioms_no_hier_net.v
link_design top -hier

puts "--- consistent design"
check_axioms

# A tool that is not hierarchy-aware makes a net with no hierarchical net and
# moves a load of n1 in the top module to it.  All its pins are in one module,
# so the hierarchical netlist needs no port for it.
set block [ord::get_db_block]
set flat_net [odb::dbNet_create $block "flat_only"]
set top_load [$block findITerm "u2/A"]
set n1 [$top_load getNet]
set n1_hier [$top_load getModNet]
$top_load disconnect
$top_load connect $flat_net

puts "--- with a net that has no hierarchical net: nothing fails"
check_axioms

# Move the load inside s1 to that net with a flat connection only.
set load [$block findITerm "s1/b1/A"]
set w [$load getNet]
set a [$load getModNet]
$load disconnect
$load connect $flat_net

puts "--- after a flat connection into s1: error"
set status [catch { check_axioms } msg]
puts "status $status"
puts $msg

# Put the loads back on their nets in both views.
$load disconnect
$load connect $w
$load connect $a
$top_load disconnect
$top_load connect $n1
$top_load connect $n1_hier
odb::dbNet_destroy $flat_net

puts "--- after putting them back: nothing fails"
check_axioms
