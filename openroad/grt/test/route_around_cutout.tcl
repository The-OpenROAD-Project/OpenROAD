# A net between the two arms of a U-shaped die, routed with no congestion
# iterations, goes around the cut-out, which every layer blocks, instead of
# straight across it.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_def route_around_cutout.def
make_tracks

set_routing_layers -signal metal2-metal10

global_route -congestion_iterations 0 -allow_congestion

set block [ord::get_db_block]
set dbu [$block getDbUnitsPerMicron]

set net [$block findNet arms]
set guides_in_cutout 0
foreach guide [$net getGuides] {
  set box [$guide getBox]
  set cx [expr ([$box xMin] + [$box xMax]) / 2]
  set cy [expr ([$box yMin] + [$box yMax]) / 2]
  if { $cx > 20 * $dbu && $cx < 40 * $dbu && $cy > 10 * $dbu } {
    incr guides_in_cutout
  }
}

check "the net is routed" { expr [llength [$net getGuides]] > 0 } 1
check "no guide of the net lies in the cut-out" { set guides_in_cutout } 0

exit_summary
