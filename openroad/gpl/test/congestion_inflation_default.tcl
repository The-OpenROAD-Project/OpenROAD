# Check normal placement flags without an extra congestion-inflation option.
set test_name congestion_inflation_default
set ::placement_calls {}
foreach command {replace_initial_place_cmd replace_nesterov_place_cmd replace_reset_cmd} {
  rename gpl::$command gpl::saved_$command
}
# The placement commands take the switches global_placement leaves in args.
proc gpl::replace_initial_place_cmd { switches skip_nesterov_place } {
  lappend ::placement_calls [list initial $switches]
}
proc gpl::replace_nesterov_place_cmd { switches } {
  lappend ::placement_calls [list nesterov $switches]
}
proc gpl::replace_reset_cmd { } {
  lappend ::placement_calls [list reset {}]
}

foreach flags {{} {-timing_driven} {-routability_driven} {-timing_driven -routability_driven}} {
  set ::placement_calls {}
  global_placement {*}$flags
  if { [llength $::placement_calls] != 3 } {
    error "placement must run both phases and reset between calls"
  }
  foreach call [lrange $::placement_calls 0 1] phase {initial nesterov} {
    lassign $call actual_phase switches
    if { $actual_phase ne $phase || $switches ne $flags } {
      error "placement phases did not receive the requested flags"
    }
  }
  if { [lindex $::placement_calls 2] ne {reset {}} } {
    error "placement was not reset"
  }
}
foreach command {replace_initial_place_cmd replace_nesterov_place_cmd replace_reset_cmd} {
  rename gpl::$command {}
  rename gpl::saved_$command gpl::$command
}
# The switches are parsed in C++; report_options parses them without placing.
if { ![catch { report_options global_placement -timing_driven_congestion_inflation }] } {
  error "the removed congestion-inflation flag must be rejected"
}
puts pass
