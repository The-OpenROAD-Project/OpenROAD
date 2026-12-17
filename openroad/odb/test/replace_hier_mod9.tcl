# replace_hier_module where the hierarchical netlist ties pins together
# that a port-by-port copy would leave apart: a port reaching a pin through
# a feedthrough of a child module, two ports sharing a net on the instance
# a module is saved from, and two ports of the instance tied by a net of
# the parent alone.  Also a port whose driver drives a pin inside the
# module too.  Timing is found between the swaps, so the swaps update it.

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

# Two ports that share a net on p stay apart in the child block OldP is
# saved to, and on q, copied from it, where one of them is unconnected.
check "p becomes a copy of OldQ, saving OldP to a child block" {
  catch { replace_hier_module p OldQ }
} 0
check "q becomes a copy of OldP, copied from the child block" {
  catch { replace_hier_module q OldP }
} 0
check "q/g/A1 reads r1's output" { pin_net q/g A1 } r1q
check "q/g/A2 has a flat net of its own" { pin_net q/g A2 } q/B
check "q/B connects q/g/A2 alone" {
  llength [[$block findNet q/B] getITerms]
} 1

# Two ports tied by a net of the parent alone stay tied.
check "l becomes a copy of NewL, copied from l2" {
  catch { replace_hier_module l NewL }
} 0
check "l/a drives l/g on fb, the net tying FO to FI" {
  list [pin_net l/a ZN] [pin_net l/g A1]
} {fb fb}
check "the path to r6 starts at r1" { startpoint r6 } r1
check "l2 becomes a copy of OldL, saving NewL to a child block" {
  catch { replace_hier_module l2 OldL }
} 0
check "l becomes a copy of NewL, copied from the child block" {
  catch { replace_hier_module l NewL }
} 0
check "l/a drives l/g on the net it had in the child block" {
  list [pin_net l/a ZN] [pin_net l/g A1]
} {l/FO l/FO}
check "l/FI is gone" { $block findNet l/FI } NULL
check "the path to r6 starts at r1 again" { startpoint r6 } r1

# A port whose driver inside the module drives a pin there too; timing
# was found before the swap, so the swap updates it.
check "o becomes a copy of NewO, copied from o2" {
  catch { replace_hier_module o NewO }
} 0
check "o/k reads o/d's output" { pin_net o/k A } oz
check "the path to r9 starts at r1" { startpoint r9 } r1

# A swap that fails after saving the module below the instance to a child
# block deletes that block: here a pin of the old module cannot leave a
# dont_touch net.
[$block findNet r1q] setDoNotTouch 1
check_error "w fails to become a copy of its child's module" {
  replace_hier_module w Leaf
} ODB-0372
check "no child block is left behind for the copied module" {
  llength [lsearch -all [lmap b [$block getChildren] { $b getName }] \
    *_swap_source]
} 0

check "net names are unique" { net_names_unique } 1

exit_summary
