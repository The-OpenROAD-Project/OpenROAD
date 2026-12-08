# The U-shaped core of repair_design_polygon_core, with a tab narrower than
# a buffer hanging from the top bar into the notch, close to the nets. The
# tab is the nearest part of the core for a buffer near it, but it cannot
# hold one: a buffer clamped into it would stick out past its edge, out of
# the core. Every buffer must still end up inside the core.
source "helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_verilog repair_design_polygon_core.v
link_design polygon_core

# The core is a U: two legs joined by a bar along the top, with a notch
# between the legs that is inside the die but outside the core, and a
# 0.38 um tab (two sites) from the bar down into the notch.
set rects {{20 20 80 280} {320 20 380 280} {20 220 380 280} {199.88 40 200.26 220}}
initialize_floorplan \
  -die_area {0 0   0 300   400 300   400 0} \
  -core_area {20 20   20 280   380 280   380 20   320 20   320 220
    200.26 220   200.26 40   199.88 40   199.88 220   80 220   80 20} \
  -site FreePDK45_38x28_10R_NP_162NW_34O

set block [ord::get_db_block]
set dbu [$block getDbUnitsPerMicron]
foreach {name x} {drvr 40 load 340} {
  set inst [$block findInst $name]
  $inst setLocation [expr { $x * $dbu }] [expr { 30 * $dbu }]
  $inst setPlacementStatus PLACED
}

create_clock -period 10 clk
set_ideal_network [get_ports clk]
source Nangate45/Nangate45.rc
set_wire_rc -layer metal3
estimate_parasitics -placement

# Every rectangle inside a U lies in one of its legs or in its top bar.
proc inside_core { inst } {
  global rects dbu
  set box [$inst getBBox]
  foreach rect $rects {
    lassign $rect x0 y0 x1 y1
    if {
      [$box xMin] >= $x0 * $dbu && [$box yMin] >= $y0 * $dbu
      && [$box xMax] <= $x1 * $dbu && [$box yMax] <= $y1 * $dbu
    } {
      return 1
    }
  }
  return 0
}

repair_design -max_wire_length 50

set buffers 0
set outside {}
foreach inst [$block getInsts] {
  if { [$inst getName] in {drvr load} } {
    continue
  }
  incr buffers
  if { ![inside_core $inst] } {
    set box [$inst getBBox]
    lappend outside [list [$inst getName] [$box xMin] [$box yMin]]
  }
}
check "repair_design inserts buffers across the notch" \
  { expr { $buffers > 0 } } 1
check "every buffer lies inside the core polygon" { set outside } {}

exit_summary
