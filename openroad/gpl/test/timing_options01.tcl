# The timing-driven global_placement flags reach the placer. Timing-driven
# behavior is covered by timing_driven_test.
source helpers.tcl
read_liberty ./library/nangate45/NangateOpenCellLibrary_typical.lib
read_lef ./nangate45.lef
read_def ./simple01-td.def

create_clock -name core_clock -period 2 clk
set_wire_rc -signal -layer metal3
set_wire_rc -clock -layer metal5

set block [ord::get_db_block]
set input {}
foreach inst [$block getInsts] {
  lappend input $inst [$inst getLocation] [$inst getPlacementStatus]
}

# Places from the input and returns the log. Resizer changes are discarded so
# every run sees the same netlist.
proc place { args } {
  foreach { inst location status } $::input {
    $inst setLocation {*}$location
    $inst setPlacementStatus $status
  }
  tee -quiet -variable log \
    [list global_placement -timing_driven -keep_resize_below_overflow 0 {*}$args]
  return $log
}

set log [place -timing_driven_net_reweight_overflow {80 50 20}]
check "reweights at each given overflow" {
  regexp {Timing-driven iteration 3/3} $log
} 1

# The share of nets weighted at the first reweight, from the debug output.
proc weighted_share { log } {
  set first [string range $log 0 [string first "Timing-driven iteration 2/" $log]]
  set nets 0
  set weighted 0
  foreach { - weight } [regexp -all -inline {net:\S+ slack:\S+ weight:(\S+)} $first] {
    incr nets
    if { $weight > 1 } {
      incr weighted
    }
  }
  return [expr { double($weighted) / $nets }]
}
set_debug_level GPL timing 1
set log [place -timing_driven_nets_percentage 100]
set_debug_level GPL timing 0
check "every net weighted" { expr { [weighted_share $log] > 0.9 } } 1

set log [place -virtual_cts]
check "virtual CTS runs" {
  regexp {Virtual CTS: set 34 virtual clock insertion delays} $log
} 1

set log [place -virtual_cts -virtual_cts_max_skew_fraction 2]
check "skew fraction reaches the placer" {
  regexp {GPL-0165\] virtual_cts_max_skew_fraction 2 out of range} $log
} 1

# repair_timing runs only on kept resizer changes, so this run keeps them.
set log [place -keep_resize_below_overflow 1 -timing_driven_repair_timing]
check "repair_timing runs" { regexp {RSZ-0100\] Repair move sequence} $log } 1

exit_summary
