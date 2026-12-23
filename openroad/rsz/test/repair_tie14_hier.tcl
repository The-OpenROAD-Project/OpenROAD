# repair_tie_fanout on a placed hierarchical design.  A load inside an
# arithmetic module gets its tie cell in front of the boundary pin of the
# module.  That tie cell has to be placed, next to a load behind the pin.
source "helpers.tcl"
source "resizer_helpers.tcl"

set test_name repair_tie14_hier

read_liberty asap7/asap7sc7p5t_INVBUF_RVT_FF_nldm_220122.lib.gz
read_liberty asap7/asap7sc7p5t_SIMPLE_RVT_FF_nldm_211120.lib.gz
read_lef asap7/asap7_tech_1x_201209.lef
read_lef asap7/asap7sc7p5t_28_R_1x_220121a.lef

read_verilog $test_name.v
link_design -hier top

proc report_placement { } {
  foreach inst [lsort -command inst_name_less [[ord::get_db_block] getInsts]] {
    lassign [$inst getLocation] x y
    puts "[$inst getName] [$inst getPlacementStatus]\
      ([ord::dbu_to_microns $x], [ord::dbu_to_microns $y])"
  }
}

proc inst_name_less { a b } {
  return [string compare [$a getName] [$b getName]]
}

# Place every instance at a location of its own.
set x 10.0
foreach inst [lsort -command inst_name_less [[ord::get_db_block] getInsts]] {
  $inst setLocation [ord::microns_to_dbu $x] [ord::microns_to_dbu 10.0]
  $inst setPlacementStatus PLACED
  set x [expr { $x + 10.0 }]
}
report_placement

repair_tie_fanout TIEHIx1_ASAP7_75t_R/H

puts "--- after repair_tie_fanout"
report_placement

check_ties TIEHIx1_ASAP7_75t_R
