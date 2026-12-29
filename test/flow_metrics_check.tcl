# Flow tests check what the flow is for: sign-off invariants against a fixed
# bound, QoR against the saved limits, and intermediates not at all.
source "helpers.tcl"
source "flow_metrics.tcl"

proc write_json { file_name values } {
  set stream [open $file_name w]
  set fields {}
  dict for { key value } $values {
    lappend fields "\"$key\": \"$value\""
  }
  puts $stream "\{[join $fields ,]\}"
  close $stream
}

# A clean routed design: met hold, no violations, setup at its limit.
set clean {
  IFP::instance_count 100
  DPL::design_area 1000
  DPL::utilization 50
  RSZ::repair_design_buffer_count 1
  RSZ::max_slew_slack 10
  RSZ::max_capacitance_slack 10
  RSZ::max_fanout_slack 10
  RSZ::worst_slack_min 0.1
  RSZ::worst_slack_max -0.1
  RSZ::tns_max -1
  RSZ::hold_buffer_count 10
  GRT::ANT::errors 0
  DRT::drv 0
  DRT::worst_slack_min 0.1
  DRT::worst_slack_max -0.1
  DRT::tns_max -1
  DRT::clock_skew 0.01
  DRT::max_slew_slack 10
  DRT::max_capacitance_slack 10
  DRT::max_fanout_slack 10
  DRT::clock_period 1
  DRT::ANT::errors 0
}

# Saved limits that accepted an antenna violation and a hold violation.
set limits [dict merge $clean {
  IFP::instance_count 120
  DPL::design_area 1200
  DRT::worst_slack_max -0.2
  DRT::tns_max -2
  DRT::worst_slack_min -0.1
  DRT::ANT::errors 1
}]

proc check { test what changes } {
  global clean limits
  set metrics_file [make_result_file $test.metrics]
  set limits_file [make_result_file $test.metrics_limits]
  write_json $metrics_file [dict merge $clean $changes]
  write_json $limits_file $limits
  puts "$what: [compare_metrics_files $test $metrics_file $limits_file]"
}

check design "clean" {}
check design "intermediates moved" {
  RSZ::worst_slack_min -1
  RSZ::hold_buffer_count 1000
  GRT::ANT::errors 5
  DRT::clock_skew 0.5
}
check design "setup past its limit" {DRT::worst_slack_max -0.3}
check design "antenna violation the limits accepted" {DRT::ANT::errors 1}
check design "hold violation the limits accepted" {DRT::worst_slack_min -0.05}
check design "max slew violated" {DRT::max_slew_slack -1}
check design "small hold violation" {DRT::worst_slack_min -0.0014}

# A made-up design, so the test does not depend on the real exceptions.
dict set metric_invariant_exceptions {excepted DRT::ANT::errors} "for this test"
check excepted "named exception within its limit" {DRT::ANT::errors 1}
check excepted "named exception past its limit" {DRT::ANT::errors 2}

# Saving limits from a run with violations writes the QoR limits and the named
# exception, and never an invariant or an intermediate.
proc check_save { test } {
  global clean test_dir test_langs
  set test_dir [make_result_test_dir "save_limits"]
  file mkdir [file join $test_dir "results"]
  set test_langs($test) "tcl"
  write_json [test_metrics_result_file $test "tcl"] \
    [dict merge $clean {DRT::ANT::errors 1 DRT::worst_slack_min -0.05}]
  save_metric_limits $test "tcl"
  puts "$test saved limits:"
  dict for { key value } [read_flat_json [test_metrics_limits_file $test]] {
    puts "  $key [format %.4g $value]"
  }
}

check_save design
check_save excepted
