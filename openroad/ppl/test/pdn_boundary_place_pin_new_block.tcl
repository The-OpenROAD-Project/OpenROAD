# place_pin -force_to_die_boundary rescans the PDN after the block is
# replaced or the top chip changes
source "helpers.tcl"
source "pdn_helpers.tcl"

proc add_vdd_stripe { xlo xhi } {
  set net [odb::dbNet_create [ord::get_db_block] "VDD"]
  $net setSpecial
  $net setSigType POWER
  set swire [odb::dbSWire_create $net "ROUTED"]
  set metal2 [[ord::get_db_tech] findLayer metal2]
  odb::dbSBox_create $swire $metal2 $xlo 292000 $xhi 296000 "STRIPE"
}

read_lef Nangate45/Nangate45.lef
read_def gcd_placed.def
add_vdd_stripe 100000 104000

set_debug_level PPL place_pin 1

place_pin -pin_name req_msg\[0\] -layer metal2 -location {51 148} \
  -force_to_die_boundary

odb::dbBlock_destroy [ord::get_db_block]
read_def gcd_placed.def
place_pin -pin_name req_msg\[0\] -layer metal2 -location {51 148} \
  -force_to_die_boundary

set other [odb::dbChip_create [ord::get_db] [ord::get_db_tech] "other"]
read_def -chip other gcd_placed.def
[ord::get_db] setTopChip $other
add_vdd_stripe 140000 144000
place_pin -pin_name req_msg\[0\] -layer metal2 -location {71 148} \
  -force_to_die_boundary

puts "pin to stripe violations: [count_pdn_shape_violations spacing]"
