# place_pin -force_to_die_boundary scans the PDN once per layer and pin size,
# and the calls reusing the scan still avoid the stripe and the supply pin
source "helpers.tcl"
source "pdn_helpers.tcl"

read_lef Nangate45/Nangate45.lef
read_def gcd_placed.def

set block [ord::get_db_block]
set metal2 [[ord::get_db_tech] findLayer metal2]

set net [odb::dbNet_create $block "VDD"]
$net setSpecial
$net setSigType POWER
set swire [odb::dbSWire_create $net "ROUTED"]
odb::dbSBox_create $swire $metal2 100000 292000 104000 296000 "STRIPE"

set pg_net [odb::dbNet_create $block "VDDP"]
$pg_net setSpecial
$pg_net setSigType POWER
set pg_term [odb::dbBTerm_create $pg_net "VDDP"]
$pg_term setSigType POWER
$pg_term setIoType INOUT

set_debug_level PPL place_pin 1

place_pin -pin_name req_msg\[0\] -layer metal2 -location {51 148} \
  -force_to_die_boundary
place_pin -pin_name req_msg\[1\] -layer metal2 -location {50.5 148} \
  -force_to_die_boundary

place_pin -pin_name VDDP -layer metal2 -location {60 148} -pin_size {2 1} \
  -force_to_die_boundary

place_pin -pin_name req_msg\[2\] -layer metal2 -location {60 148} \
  -force_to_die_boundary

# a place_pins run, even an aborted one, drops the scans
catch {
  place_pins -hor_layers metal3 -ver_layers metal2 -min_distance 100
}
place_pin -pin_name req_msg\[3\] -layer metal2 -location {52 148} \
  -force_to_die_boundary

puts "pin to stripe violations: [count_pdn_shape_violations spacing]"
puts "pin violations against PG pins: [count_pg_pin_violations spacing]"
