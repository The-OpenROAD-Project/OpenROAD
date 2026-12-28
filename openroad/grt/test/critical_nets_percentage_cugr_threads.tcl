# Timing-driven CUGR estimates global-route parasitics and sweeps net slacks
# in parallel when OpenROAD has more than one thread: the first full
# estimate, the batched re-estimate of rerouted nets before each later
# slack update, and the slack sweep itself. What is intended: the thread
# count changes how fast, never what. This routes the
# critical_nets_percentage_cugr setup, which runs every CUGR stage, at 1
# thread and again at 4, and fails unless the guides are byte-identical and
# every pin's slew and slack, which follow from every net's parasitics, are
# equal.
source "helpers.tcl"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_liberty "sky130hs/sky130hs_tt.lib"
read_def "critical_nets_percentage.def"
read_sdc "critical_nets_percentage.sdc"

source "sky130hs/sky130hs.rc"
set_wire_rc -signal -layer "met2"
set_wire_rc -clock -layer "met5"
set_propagated_clock [all_clocks]
set_routing_layers -signal met1-met5 -clock met3-met5
set_global_routing_layer_adjustment met1-met5 0.8

proc route_at { threads } {
  set_thread_count $threads
  estimate_parasitics -placement
  set output ""
  tee -variable output -quiet {
    global_route -use_cugr -verbose
  }
  if { ![regexp {Total wirelength:\s+[0-9]+\s+um} $output] } {
    utl::error GRT 719 "global_route at $threads threads reported no wirelength."
  }
  set guides [make_result_file "critical_nets_percentage_cugr_threads_$threads.guide"]
  write_guides $guides
  estimate_parasitics -global_routing
  set f [open $guides r]
  set text [read $f]
  close $f
  set timing {}
  foreach pin [get_pins -hierarchical *] {
    lappend timing [get_full_name $pin] \
      [get_property $pin slew_max] [get_property $pin slack_max]
  }
  return [list $text $timing]
}

lassign [route_at 1] guides_1 timing_1
lassign [route_at 4] guides_4 timing_4

if { $guides_1 ne $guides_4 } {
  utl::error GRT 720 "Guides at 4 threads differ from 1 thread."
}
if { [llength $timing_1] == 0 } {
  utl::error GRT 721 "No pins to compare."
}
foreach {pin slew_1 slack_1} $timing_1 {pin_4 slew_4 slack_4} $timing_4 {
  if { $pin ne $pin_4 || $slew_1 ne $slew_4 || $slack_1 ne $slack_4 } {
    utl::error GRT 722 "Pin $pin at 4 threads (slew $slew_4, slack $slack_4)\
      differs from 1 thread (slew $slew_1, slack $slack_1)."
  }
}

puts "pass"
exit 0
