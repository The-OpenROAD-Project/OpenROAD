# a place_pin reusing the PDN scan on a polygon die still avoids the stripe
source "helpers.tcl"
source "pdn_helpers.tcl"

read_lef Nangate45/Nangate45.lef
read_def polygon_u.def

set block [ord::get_db_block]
set tech [ord::get_db_tech]
set net [odb::dbNet_create $block "VDD"]
$net setSpecial
$net setSigType POWER
set swire [odb::dbSWire_create $net "ROUTED"]
odb::dbSBox_create $swire [$tech findLayer metal2] 60000 26000 80000 30000 \
  "STRIPE"

set_debug_level PPL place_pin 1

place_pin -pin_name notch_floor -layer metal2 -location {38 15} \
  -force_to_die_boundary
place_pin -pin_name notch_left -layer metal2 -location {35 15} \
  -force_to_die_boundary

puts "pin to stripe violations: [count_pdn_shape_violations spacing]"
