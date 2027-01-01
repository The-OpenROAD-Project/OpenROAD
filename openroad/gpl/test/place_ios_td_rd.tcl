# -place_ios with combined -timing_driven and -routability_driven.
# Non-virtual timing-driven repair_design appends new instances past fillers in
# nb_gcells_, and routability cutFillerCells()/restoreRemovedFillers() later
# swap-and-pops nb_gcells_; incremental IO gradient refreshes must stay in
# bounds and place every port on track.

source helpers.tcl
read_liberty ./library/nangate45/NangateOpenCellLibrary_typical.lib

read_lef ./nangate45.lef
read_def ./simple01-td.def

create_clock -name core_clock -period 0.5 clk

set_wire_rc -signal -layer metal3
set_wire_rc -clock -layer metal5

set block [ord::get_db_block]
foreach bterm [$block getBTerms] {
  foreach bpin [$bterm getBPins] {
    $bpin setPlacementStatus PLACED
  }
}

set_placer_config -io_pin_hor_layers metal5 -io_pin_ver_layers metal6
global_placement -timing_driven -timing_driven_repair_timing \
  -routability_driven -routability_use_grt \
  -routability_target_rc_metric 0.20 -place_ios

foreach bterm [$block getBTerms] {
  set name [$bterm getName]
  set bpins [$bterm getBPins]
  if { [llength $bpins] != 1 } {
    error "$name has [llength $bpins] bpins, expected exactly 1"
  }
  set bpin [lindex $bpins 0]
  if { [$bpin getPlacementStatus] ne "PLACED" } {
    error "$name is [$bpin getPlacementStatus], expected PLACED"
  }
  set box [lindex [$bpin getBoxes] 0]
  set cx [expr { ([$box xMin] + [$box xMax]) / 2 }]
  set cy [expr { ([$box yMin] + [$box yMax]) / 2 }]
  set layer [$box getTechLayer]
  set grid [$block findTrackGrid $layer]
  if { [$layer getDirection] eq "HORIZONTAL" } {
    set coord $cy
    set tracks [$grid getGridY]
  } else {
    set coord $cx
    set tracks [$grid getGridX]
  }
  if { [lsearch -exact -integer $tracks $coord] < 0 } {
    error "$name is at $coord on [$layer getName], not on a track"
  }
}

puts pass
