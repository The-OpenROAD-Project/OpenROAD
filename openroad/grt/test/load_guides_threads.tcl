# Guides read back from the database are post-processed per net, in
# parallel when OpenROAD has more than one thread. What is intended: the
# thread count changes how fast, never what. This saves the guides of a
# global route, reads them back in a fresh process at 1 thread and at 4,
# and fails unless the routes made from them are identical.
set test_name load_guides_threads
source "helpers.tcl"

read_liberty "sky130hs/sky130hs_tt.lib"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_def "gcd_sky130.def"

set_routing_layers -signal met1-met5
global_route
write_db [make_result_file "${test_name}.odb"]

proc segments_at { threads } {
  global test_name
  set segs [make_result_file "${test_name}.segs"]
  file delete $segs
  exec [info nameofexecutable] -no_splash -no_init -exit -threads $threads \
    [file join [file dirname [info script]] "${test_name}_reload.tcl"]
  set f [open $segs r]
  set text [read $f]
  close $f
  return $text
}

set segments_1 [segments_at 1]
set segments_4 [segments_at 4]
if { [string length $segments_1] == 0 } {
  error "No routes were read back."
}
if { $segments_1 ne $segments_4 } {
  error "Routes read back at 4 threads differ from 1 thread."
}

puts "pass"
exit 0
