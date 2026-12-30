source "helpers.tcl"

proc expect_error { code cmd } {
  if { ![catch { uplevel 1 $cmd } msg] } {
    error "Expected error $code from {$cmd}, but succeeded"
  }
  if { $msg ne $code } {
    error "Expected error $code from {$cmd}, got: $msg"
  }
}

set metrics_file [make_result_file "metrics.json"]

utl::open_metrics $metrics_file

utl::metric_integer "integer0" -1
utl::metric_integer "integer1" 0
utl::metric_integer "integer2" 1
utl::metric_integer "integer3" 2307209767

utl::metric_float "float0" 0
utl::metric_float "float1" 1e3
utl::metric_float "float2" 1e39
utl::metric_float "float3" nan
utl::metric_float "float4" INF
utl::metric_float "float5" -INF

utl::metric "string0" ""
utl::metric "string1" "one"
utl::metric "string_escaped" "say \"hi\" \\ line1\n\tindented"
utl::metric_integer "key\"with\\quotes" 7

utl::set_metrics_stage "stage1__{}"
utl::metric_integer "stage_int" 42
utl::metric_float "stage_float" 2.5
utl::metric "stage_str" "in_stage1"

if { ![utl::has_metric "stage_int"] } {
  error "Expected has_metric stage_int to be true"
}
if { ![utl::has_metric "integer0"] } {
  error "Expected has_metric integer0 fallback to be true in stage1"
}
if { [utl::has_metric "no_such_metric"] } {
  error "Expected has_metric no_such_metric to be false"
}
if { [utl::get_metric_integer "stage_int"] != 42 } {
  error "Unexpected stage_int value"
}
if { [utl::get_metric_float "stage_float"] != 2.5 } {
  error "Unexpected stage_float value"
}
if { [utl::get_metric_string "stage_str"] ne "in_stage1" } {
  error "Unexpected stage_str value"
}

utl::push_metrics_stage "stage2__{}"
utl::metric_integer "nested" 99
if { [utl::get_metric_integer "nested"] != 99 } {
  error "Unexpected nested value"
}
set popped [utl::pop_metrics_stage]
if { $popped ne "stage2__{}" } {
  error "Unexpected popped stage: $popped"
}
if { [utl::get_metric_integer "stage_int"] != 42 } {
  error "Stage1 was not restored after pop"
}

utl::clear_metrics_stage
if { [utl::pop_metrics_stage] ne "" } {
  error "Expected empty pop after clear_metrics_stage"
}

if { [utl::get_metric_integer "stage1__stage_int"] != 42 } {
  error "Unexpected stage1__stage_int value"
}
if { [utl::get_metric_integer "stage2__nested"] != 99 } {
  error "Unexpected stage2__nested value"
}
if { [utl::get_metric_integer "integer3"] != 2307209767 } {
  error "Unexpected integer3 value"
}
if { [utl::get_metric_string "string1"] ne "one" } {
  error "Unexpected string1 value"
}
if { [utl::get_metric_string "string_escaped"] ne "say \"hi\" \\ line1\n\tindented" } {
  error "Unexpected string_escaped value"
}

utl::add_metrics_policy "policy_first" "keep_first" false
utl::add_metrics_policy "policy_last__.*" "KeepLast" true
utl::add_metrics_policy "policy_drop__.*" "remove" true
utl::metric_integer "policy_first" 10
utl::metric_integer "policy_first" 20
utl::metric_integer "policy_last__a" 1
utl::metric_integer "policy_last__b" 2
utl::metric_integer "policy_drop__x" 99

if { [utl::get_metric_integer "policy_first"] != 10 } {
  error "Expected KeepFirst policy to keep 10"
}
if { [utl::get_metric_integer "policy_last__b"] != 2 } {
  error "Expected KeepLast policy to keep policy_last__b"
}
if { [utl::has_metric "policy_last__a"] } {
  error "Expected policy_last__a to be removed by KeepLast"
}
if { [utl::has_metric "policy_drop__x"] } {
  error "Expected policy_drop__x to be removed by Remove"
}

utl::report_metrics "stage1__*"
utl::report_metrics "integer*"
utl::report_metrics

utl::close_metrics $metrics_file
diff_files "metrics.jsonok" $metrics_file

if { [utl::get_metric_float "integer0"] != -1.0 } {
  error "Expected integer0 to convert to -1.0"
}
if { [utl::get_metric_string "integer2"] ne "1" } {
  error "Expected integer2 to convert to \"1\""
}
if { [utl::get_metric_string "float1"] ne "1000.000000" } {
  error "Expected float1 to convert to \"1000.000000\""
}

expect_error "UTL-0206" { utl::get_metric_integer "string1" }
expect_error "UTL-0206" { utl::get_metric_integer "float1" }
expect_error "UTL-0206" { utl::get_metric_float "string1" }
expect_error "UTL-0207" { utl::get_metric_integer "no_such_metric" }
expect_error "UTL-0208" [list utl::set_metrics_stage "bad_{"]
expect_error "UTL-0209" { utl::push_metrics_stage "no_placeholder" }
expect_error "UTL-0210" { utl::metric "" "val" }
expect_error "UTL-0211" { utl::open_metrics "" }
expect_error "UTL-0212" { utl::metric_float "bad_float" "1.5abc" }
expect_error "UTL-0212" { utl::metric_float "bad_float" "not_a_number" }
expect_error "UTL-0214" { utl::add_metrics_policy "k" "invalid_policy" false }
expect_error "UTL-0215" { utl::add_metrics_policy "" "remove" false }
expect_error "UTL-0216" { utl::add_metrics_policy "\[unclosed" "remove" true }
expect_error "UTL-0207" { utl::get_metric_integer "policy_last__a" }
expect_error "UTL-0207" { utl::get_metric_integer "policy_drop__x" }
expect_error "UTL-0011" { utl::close_metrics "not_open.json" }
