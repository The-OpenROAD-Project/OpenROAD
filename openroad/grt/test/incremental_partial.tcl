# global_route -start_incremental/-end_incremental on a design where only
# some nets have guides: the guided nets keep their guides, cells and the
# resources they use, and the nets without guides are routed around them.
# The router holds no routes only in a new process, so the cases on a
# design read from odb run in one (incremental_partial_case.tcl).
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_def gcd.def

global_route
write_db [make_result_file "incremental_partial_routed.odb"]

set case_script [file join [file dirname [info script]] \
  "incremental_partial_case.tcl"]
proc run_case { name } {
  set ::env(GRT_PARTIAL_CASE) $name
  puts [exec [info nameofexecutable] -no_splash -no_init -exit \
    -threads [thread_count] $::case_script 2>@1]
}

# A design routed with congestion accepted, for the congestion cases.
set_global_routing_layer_adjustment metal2 0.9
set_global_routing_layer_adjustment metal3 0.9
set_global_routing_layer_adjustment metal4-metal10 1
set_routing_layers -signal metal2-metal10
global_route -allow_congestion
write_db [make_result_file "incremental_partial_congested.odb"]

foreach name {partial abandoned selected uncovered guided congested congested_allowed cugr} {
  run_case $name
}

# In the process that routed the design the router has its routes, and a
# bracket updates them, also when some nets were left unrouted: it neither
# restores the guides again nor routes the nets the route skipped.
proc total_demand { log } {
  regexp {\nTotal\s+(\d+)\s+(\d+)} $log -> resource demand
  return $demand
}

set block [ord::get_db_block]
set clk [$block findNet clk]
$clk clearGuides
set fanout [expr { [$clk getTermCount] - 1 }]
tee -quiet -variable log [list global_route -verbose -allow_congestion \
  -skip_large_fanout_nets $fanout]
set demand [total_demand $log]
check "the skipped net has no guides" {
  llength [$clk getGuides]
} 0
tee -quiet -variable log [list global_route -start_incremental]
check "a bracket after an in-process route does not start from the guides" {
  string first "GRT-0339" $log
} -1
tee -quiet -variable log [list global_route -end_incremental -verbose \
  -allow_congestion]
check "a bracket after an in-process route keeps its demand" {
  total_demand $log
} $demand
check "a net the in-process route skipped stays skipped" {
  llength [$clk getGuides]
} 0

exit_summary
