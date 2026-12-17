# A second global_route -start_incremental before -end_incremental (as after
# a bracket abandoned by a full global_route) restarts the bracket, and both
# of its callbacks forward every buffer removal to the router, which merges
# the routes of the two nets once. Read from odb, every guided net starts
# with routes restored from its guides. Rerouting every net afterwards must
# not underflow the edge usage of a merged route (GRT-0228/0229).
source "helpers.tcl"
read_liberty "sky130hs/sky130hs_tt.lib"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_db "sky130hs/gcd_grt.db"

global_route -start_incremental
global_route -start_incremental
remove_buffers
global_route -end_incremental

# Move every cell by one site so the next bracket reroutes every net.
global_route -start_incremental
foreach inst [[ord::get_db_block] getInsts] {
  if { [[$inst getMaster] getType] eq "CORE" && ![$inst isFixed] } {
    lassign [$inst getLocation] x y
    $inst setLocation [expr { $x + 460 }] $y
  }
}
global_route -end_incremental
puts "pass"
