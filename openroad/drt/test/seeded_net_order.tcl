# fresh router, same placement and guides
source "helpers.tcl"

proc route_trial { name args } {
  set script [make_result_file seeded_net_order/$name.tcl]
  set log [make_result_file seeded_net_order/$name.log]
  set def [make_result_file seeded_net_order/$name.def]
  set stream [open $script w]
  puts $stream {
    read_lef Nangate45/Nangate45_tech.lef
    read_lef Nangate45/Nangate45_stdcell.lef
    read_def gcd_nangate45_preroute.def
    read_guides gcd_nangate45.route_guide
  }
  puts $stream [list detailed_route -droute_end_iter 0 {*}$args]
  puts $stream [list write_def $def]
  close $stream
  exec [info nameofexecutable] -no_init -no_splash -threads 1 -exit $script > $log 2>@1
  set stream [open $def]
  set result [read $stream]
  close $stream
  return $result
}

if { [route_trial default] ne [route_trial zero -or_seed 2 -or_k 0] } {
  error "Zero swaps changed the default routing"
}
set first [route_trial first -or_seed 1 -or_k 1]
if { $first ne [route_trial repeat -or_seed 1 -or_k 1] } {
  error "Routing with a fixed seed was not reproducible"
}
# both options affect routing on this design
if { $first eq [route_trial new_seed -or_seed 2 -or_k 1] } {
  error "Changing -or_seed had no effect on routing"
}
if { $first eq [route_trial more_swaps -or_seed 1 -or_k 2] } {
  error "Changing -or_k had no effect on routing"
}
puts "pass"
