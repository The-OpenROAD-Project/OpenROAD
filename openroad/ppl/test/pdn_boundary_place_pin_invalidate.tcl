# place_pin -force_to_die_boundary rescans the PDN after the PDN, the
# obstructions, or the die area change between calls
source "helpers.tcl"
source "pdn_helpers.tcl"

read_lef Nangate45/Nangate45.lef
read_def gcd_placed.def

set block [ord::get_db_block]
set metal2 [[ord::get_db_tech] findLayer metal2]

set net [odb::dbNet_create $block "VDD"]
$net setSpecial
$net setSigType POWER

set_debug_level PPL place_pin 1

place_pin -pin_name req_msg\[0\] -layer metal2 -location {20 148} \
  -force_to_die_boundary

set swire [odb::dbSWire_create $net "ROUTED"]
odb::dbSBox_create $swire $metal2 100000 292000 104000 296000 "STRIPE"
place_pin -pin_name req_msg\[1\] -layer metal2 -location {51 148} \
  -force_to_die_boundary

odb::dbSWire_destroy $swire
place_pin -pin_name req_msg\[2\] -layer metal2 -location {51 148} \
  -force_to_die_boundary

set obs [odb::dbObstruction_create $block $metal2 140000 292000 144000 296000]
place_pin -pin_name req_msg\[3\] -layer metal2 -location {71 148} \
  -force_to_die_boundary

# the stripe reaches the top edge only after the die grows
set swire [odb::dbSWire_create $net "ROUTED"]
odb::dbSBox_create $swire $metal2 180000 300000 184000 304000 "STRIPE"
place_pin -pin_name req_msg\[4\] -layer metal2 -location {30 148} \
  -force_to_die_boundary
place_pin -pin_name req_msg\[5\] -layer metal2 -location {40 148} \
  -force_to_die_boundary

$block setDieArea [odb::new_Rect 0 0 296000 304000]
place_pin -pin_name req_msg\[6\] -layer metal2 -location {91 152} \
  -force_to_die_boundary

puts "pin to stripe violations: [count_pdn_shape_violations spacing]"
puts "pin to obstruction violations:\
  [count_rect_violations metal2 {{140000 292000 144000 296000}} spacing]"
