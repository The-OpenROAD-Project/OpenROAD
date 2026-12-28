# Linking a second netlist replaces the first: no hierarchical net and no
# module of the first netlist is left.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_liberty Nangate45/Nangate45_typ.lib

proc report_netlist { } {
  set names {}
  foreach net [get_nets -hierarchical *] {
    lappend names [get_full_name $net]
  }
  puts "nets: [lsort $names]"
  set block [ord::get_db_block]
  set names {}
  foreach net [$block getNets] {
    lappend names [$net getName]
  }
  puts "flat nets: [lsort $names]"
  foreach module [$block getModules] {
    set names {}
    foreach mod_net [$module getModNets] {
      lappend names [$mod_net getName]
    }
    puts "module [$module getName] hierarchical nets: [lsort $names]"
  }
  check_axioms
}

read_verilog relink_hier1.v
link_design top -hier
puts "--- first netlist"
report_netlist

read_verilog relink_hier2.v
link_design top -hier
puts "--- second netlist"
report_netlist
