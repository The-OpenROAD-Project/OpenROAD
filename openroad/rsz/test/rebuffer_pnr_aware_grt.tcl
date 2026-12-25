# repair_timing -setup -pnr_aware after global routing: every inserted
# instance must be on a row origin and the site grid.
source "helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup1.def
initialize_floorplan -die_area "0 0 40 1200" \
  -core_area "0 0 40 1200" \
  -site FreePDK45_38x28_10R_NP_162NW_34O

source Nangate45/Nangate45.vars
source Nangate45/Nangate45.rc
source $tracks_file

create_clock -period 0.3 clk
set_propagated_clock clk

detailed_placement

source Nangate45/Nangate45.rc
set_wire_rc -resistance 0.0001 -capacitance 0.00001
set_routing_layers -signal $global_routing_layers
global_route
estimate_parasitics -global_routing

report_worst_slack -max

set block [ord::get_db_block]
set before {}
foreach inst [$block getInsts] {
  dict set before [$inst getName] 1
}

repair_timing -setup -pnr_aware

report_worst_slack -max

set site_width [[[lindex [$block getRows] 0] getSite] getWidth]
set row_origins {}
foreach row [$block getRows] {
  dict set row_origins [[$row getBBox] yMin] 1
}

set new 0
set failures 0
foreach inst [$block getInsts] {
  if { [dict exists $before [$inst getName]] } {
    continue
  }
  incr new
  lassign [$inst getLocation] x y
  if { ![dict exists $row_origins $y] } {
    puts "FAIL [$inst getName] y=$y is not a row origin"
    incr failures
  }
  if { $x % $site_width != 0 } {
    puts "FAIL [$inst getName] x=$x is not site aligned"
    incr failures
  }
}
puts "inserted $new instances, $failures placement failures"

# Slack with fresh parasitics.
global_route
estimate_parasitics -global_routing
report_worst_slack -max
