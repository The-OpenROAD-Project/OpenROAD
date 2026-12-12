# Post-detailed-route repair_antennas in a CUGR session: each iteration
# inserts diodes, reroutes the repaired nets, and reruns detailed routing.
# The next iteration then adopts the repaired nets' CUGR demand from their
# new wires, so its adoption counts match the first iteration's, and no
# net is left with guides only.
source "helpers.tcl"
# Suppress DRT init logging: region/guide query sizes are a function of the
# exact route geometry, not the repair contract this test locks.
suppress_message DRT 33
suppress_message DRT 36
suppress_message DRT 167
suppress_message DRT 168
suppress_message DRT 178
suppress_message DRT 179
suppress_message DRT 349
read_liberty "sky130hs/sky130hs_tt.lib"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_def "gcd_sky130.def"

set_placement_padding -global -left 2 -right 2
set_global_routing_layer_adjustment met2-met3 0.15
set_routing_layers -signal met1-met3
global_route -use_cugr

detailed_route -verbose 0

set_debug_level GRT repair_antennas 1
check_antennas
repair_antennas -iterations 3
check_antennas
check_placement

set guide_only_nets 0
foreach net [[ord::get_db_block] getNets] {
  if {
    ![$net isSpecial] && [llength [$net getGuides]] > 0
    && [$net getWire] == "NULL"
  } {
    incr guide_only_nets
  }
}
puts "Nets with guides but no wires: $guide_only_nets"
