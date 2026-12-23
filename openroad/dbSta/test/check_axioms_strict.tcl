# check_axioms raises an error when a hierarchy consistency rule is violated.
# Constructs that are legal but suspect are warnings and do not fail it.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog check_axioms_strict.v
link_design top -hier

puts "--- consistent design: lint is reported, nothing fails"
check_axioms

# Tie a pin inside s1 to the flat net only, the way a tool that is not
# hierarchy-aware would.  The hierarchical net of that flat net in s1 does
# not get the pin, so the two views disagree.
set block [ord::get_db_block]
set iterm [$block findITerm "s1/b2/A"]
$iterm disconnect
$iterm connect [$block findNet "w"]

puts "--- after a flat-only connection: error"
set status [catch { check_axioms } msg]
puts "status $status"
puts $msg
