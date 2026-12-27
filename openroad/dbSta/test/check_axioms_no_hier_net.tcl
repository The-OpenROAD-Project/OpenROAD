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

# n1 is inside the top module and has no hierarchical net.  Move the load
# inside s1 to it with a flat connection only.
set block [ord::get_db_block]
set load [$block findITerm "s1/b1/A"]
set w [$load getNet]
set a [$load getModNet]
$load disconnect
$load connect [$block findNet "n1"]

puts "--- after a flat connection into s1: error"
set status [catch { check_axioms } msg]
puts "status $status"
puts $msg

# Put the load back on its net in both views.
$load disconnect
$load connect $w
$load connect $a

puts "--- after putting it back: nothing fails"
check_axioms
