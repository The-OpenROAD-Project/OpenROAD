# global_placement -custom_net_weights pulls a weighted net shorter and
# rejects bad lists.
source helpers.tcl
read_lef ./nangate45.lef
read_def ./gcd.def

set block [ord::get_db_block]
set input {}
foreach inst [$block getInsts] {
  lappend input $inst [$inst getLocation] [$inst getPlacementStatus]
}

proc restore_input { } {
  foreach { inst location status } $::input {
    $inst setLocation {*}$location
    $inst setPlacementStatus $status
  }
}

# The signal net with the most pins.
set net_name ""
set most_pins 0
foreach net [$block getNets] {
  set pins [llength [$net getITerms]]
  if { [$net getSigType] == "SIGNAL" && $pins > $most_pins } {
    set net_name [$net getName]
    set most_pins $pins
  }
}

proc net_hpwl { } {
  set box [[$::block findNet $::net_name] getTermBBox]
  return [expr { [$box dx] + [$box dy] }]
}

restore_input
global_placement -skip_initial_place
set hpwl_default [net_hpwl]

restore_input
tee -quiet -variable log \
  [list global_placement -skip_initial_place \
     -custom_net_weights [list $net_name 20]]
check "weighted net reported" {
  regexp {Custom wirelength weights on 1 of 1 listed nets} $log
} 1
check "weighted net is shorter" { expr { [net_hpwl] < $hpwl_default } } 1

check_error "unknown net" {
  global_placement -custom_net_weights {no_such_net 2}
} GPL-0436
check_error "odd list" {
  global_placement -custom_net_weights [list $net_name]
} GPL-0437

exit_summary
