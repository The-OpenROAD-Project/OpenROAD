# New cells stay off two abutting macros under placement parasitics
source helpers.tcl
read_liberty Nangate45/Nangate45_typ.lib
read_liberty Nangate45/fakeram45_1024x32.lib
read_lef Nangate45/Nangate45.lef
read_lef Nangate45/fakeram45_1024x32.lef
read_verilog buffers_off_macros.v
link_design top

initialize_floorplan -die_area {0 0 500 400} -core_area {10 10 490 390} \
  -site FreePDK45_38x28_10R_NP_162NW_34O
make_tracks
place_pin -pin_name clk -layer metal3 -location {0 200} \
  -pin_size {0.14 0.14} -force_to_die_boundary
place_pin -pin_name in1 -layer metal3 -location {0 190} \
  -pin_size {0.14 0.14} -force_to_die_boundary

set block [ord::get_db_block]
set dbu [$block getDbUnitsPerMicron]
proc put { name x y { status PLACED } } {
  set inst [$::block findInst $name]
  $inst setLocation [expr { round($x * $::dbu) }] [expr { round($y * $::dbu) }]
  $inst setPlacementStatus $status
}
put ram0 150.1 39.2 FIRM
put ram1 254.6 39.2 FIRM
put src 30 200
foreach i { 0 1 2 } y { 150 200 250 } {
  put dst$i 460 $y
}
for { set i 0 } { $i < 16 } { incr i } {
  put l$i [expr { 30 + 30 * ($i % 4) }] [expr { 40 + 100 * ($i / 4) }]
  put r$i [expr { 390 + 25 * ($i % 4) }] [expr { 40 + 100 * ($i / 4) }]
}
detailed_placement

create_clock -name clk -period 10 [get_ports clk]
set_propagated_clock [all_clocks]
set_clock_uncertainty -hold 0.5 [get_clocks clk]
set_input_delay -min 2.0 -clock clk [get_ports in1]
source Nangate45/Nangate45.rc
set_wire_rc -signal -layer metal3
set_wire_rc -clock -layer metal5
estimate_parasitics -placement

set macros {}
foreach ram { ram0 ram1 } {
  lappend macros [[$block findInst $ram] getBBox]
}
proc locations { } {
  set locs {}
  foreach inst [$::block getInsts] {
    dict set locs [$inst getName] [$inst getLocation]
  }
  return $locs
}
proc report_new_cells { step before } {
  set new 0
  set on_macro 0
  foreach inst [$::block getInsts] {
    if { [dict exists $before [$inst getName]] } {
      continue
    }
    incr new
    set box [$inst getBBox]
    foreach macro $::macros {
      if {
        [$box xMin] < [$macro xMax] && [$box xMax] > [$macro xMin]
        && [$box yMin] < [$macro yMax] && [$box yMax] > [$macro yMin]
      } {
        incr on_macro
        break
      }
    }
  }
  puts "$step: $new new cells, $on_macro on a macro"
}

set orig [locations]
set before $orig
repair_clock_nets -max_wire_length 50
report_new_cells repair_clock_nets $before
set before [locations]
repair_design -max_wire_length 50
report_new_cells repair_design $before

# With routing layers, the bins are the router's gcells.
set_routing_layers -signal metal2-metal10 -clock metal2-metal10
set before [locations]
repair_timing -hold -hold_margin 0 -max_buffer_percent 100
report_new_cells "repair_timing -hold" $before

set before [locations]
detailed_placement
set max_move 0
foreach inst [$block getInsts] {
  set name [$inst getName]
  if { [dict exists $orig $name] } {
    continue
  }
  lassign [dict get $before $name] x0 y0
  lassign [$inst getLocation] x y
  set max_move [expr { max($max_move, abs($x - $x0) + abs($y - $y0)) }]
}
puts [format "detailed_placement moved new cells at most %.1f um" \
  [expr { $max_move / double($dbu) }]]
