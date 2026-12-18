# replace_arith_modules with an arithmetic instance (MACC) whose child (ALU)
# is also on a critical path: only the outer one is swapped, which replaces
# the inner one with its own child.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog replace_arith_modules_nested.v
link_design top -hier
create_clock -period 0.05 clk
set_debug_level ODB replace_design_check_sanity 1

report_checks -through r2/D -format end
report_checks -through r3/D -format end
replace_arith_modules -path_count 10
report_checks -through r2/D -format end
report_checks -through r3/D -format end

foreach module [[ord::get_db_block] getModules] {
  set mod_inst [$module getModInst]
  if { $mod_inst ne "NULL" } {
    puts "module [$module getName] of [$mod_inst getHierarchicalName]"
  }
}
