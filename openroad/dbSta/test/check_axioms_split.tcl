# check_axioms raises an error when the hierarchical nets of one flat net are
# not connected to each other.  Every pin of the flat net is then still on a
# hierarchical net, but some have no driver in the hierarchical netlist.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog check_axioms_split.v
link_design top -hier

puts "--- consistent design"
check_axioms

# Move the pin of s2 to a hierarchical net of its own in the top module.
# The flat net still joins the driver to the load in s2.
set block [ord::get_db_block]
set mod_iterm [[$block findModInst "s2"] findModITerm "a"]
$mod_iterm disconnect
set split [odb::dbModNet_create [$block getTopModule] "w_split"]
$mod_iterm connect $split

puts "--- after splitting the hierarchical net in the top module: error"
set status [catch { check_axioms } msg]
puts "status $status"
puts $msg

# Join it again.
$mod_iterm disconnect
$mod_iterm connect [[$block getTopModule] getModNet "w"]
odb::dbModNet_destroy $split

puts "--- after joining it again: nothing fails"
check_axioms
