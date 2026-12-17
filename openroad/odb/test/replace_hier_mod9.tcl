# replace_hier_module where the hierarchical netlist ties pins together
# that a port-by-port copy would leave apart: a port reaching a pin through
# a feedthrough of a child module.

source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef

read_verilog replace_hier_mod9.v
link_design top -hier
create_clock -period 1 clk

set block [ord::get_db_block]
set_debug_level ODB replace_design_check_sanity 1

proc net_names { } {
  return [lsort [lmap n [$::block getNets] { $n getName }]]
}

# The net on an instance's pin, by hierarchical instance name.
proc pin_net { inst_name pin } {
  set inst [$::block findInst $inst_name]
  if { $inst eq "NULL" } {
    return "no instance"
  }
  set net [[$inst findITerm $pin] getNet]
  if { $net eq "NULL" } {
    return "no net"
  }
  return [$net getName]
}

# The instance the worst path through a register's D pin starts at.
proc startpoint { reg } {
  set path [lindex [find_timing_paths -through [get_pins $reg/D]] 0]
  set pin [get_full_name [get_property $path startpoint]]
  return [file dirname $pin]
}

proc net_names_unique { } {
  expr { [llength [net_names]] == [llength [lsort -unique [net_names]]] }
}

# A port reaching a pin through a feedthrough of a child module, copied
# from an instance in the top block, then from a child block.
check "t becomes a copy of NewT, copied from t2" {
  catch { replace_hier_module t NewT }
} 0
check "t/b reads r1's output through t/ft" { pin_net t/b A } r1q
check "the path to r2 starts at r1" { startpoint r2 } r1
check "t2 becomes OldT again, saving NewT to a child block" {
  catch { replace_hier_module t2 OldT }
} 0
check "t becomes a copy of NewT, copied from the child block" {
  catch { replace_hier_module t NewT }
} 0
check "t/b reads r1's output through t/ft again" { pin_net t/b A } r1q
check "the path to r2 starts at r1 again" { startpoint r2 } r1

check "net names are unique" { net_names_unique } 1

exit_summary
