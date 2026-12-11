# When negotiation leaves cells to the diamond search, DPL-0706 says why.
# Global placement left standard cells on top of fixed tiles and blocks;
# those the diamond search gets are counted as started over fixed
# instances, and the fixed instances are listed by hierarchy.
source "helpers.tcl"
read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130hd_std_cell.lef
read_lef cell_on_block2.lef
read_def cell_on_block2.def
set_placement_padding -global -right 4

# The movable cells that start overlapping a fixed instance, and the
# group DPL-0706 lists the fixed instance under: "in <parent hierarchy>",
# or "on <instance>" at the top level.
set block [ord::get_db_block]
set fixed {}
foreach inst [$block getInsts] {
  if { [$inst isFixed] } {
    lappend fixed $inst
  }
}
set over_fixed 0
set fixed_where {}
foreach inst [$block getInsts] {
  if { [$inst isFixed] } {
    continue
  }
  set box [$inst getBBox]
  foreach f $fixed {
    set fb [$f getBBox]
    if {
      [$fb xMin] < [$box xMax] && [$box xMin] < [$fb xMax]
      && [$fb yMin] < [$box yMax] && [$box yMin] < [$fb yMax]
    } {
      incr over_fixed
      set name [$f getName]
      set sep [string last "." $name]
      if { $sep < 0 } {
        lappend fixed_where "on $name"
      } else {
        lappend fixed_where "in [string range $name 0 [expr { $sep - 1 }]]"
      }
      break
    }
  }
}

tee -quiet -variable log { detailed_placement }

check "negotiation hands cells to the diamond search" \
  { regexp {DPL-0700\].*Using diamond search for (\d+)} $log - handed } 1
check "DPL-0706 explains it" \
  { regexp {DPL-0706\] Diamond search took (\d+) cells} $log - took } 1
check "DPL-0706 counts the cells it was handed" { set took } $handed
check "they started over fixed instances" \
  { regexp {\n +(\d+) started on top of fixed instances} $log - started } 1
check "some did" { expr { $started > 0 } } 1
check "no more than started over one" \
  { expr { $started <= $over_fixed } } 1
check "the fixed instances are listed" \
  { regexp {Fixed instances they started on:\n +\d+ ((?:in|on) \S+)} \
      $log - where } 1
check "over the fixed instances they overlap" \
  { expr { $where in $fixed_where } } 1

exit_summary
