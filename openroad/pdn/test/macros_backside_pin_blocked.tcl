# test for rejecting a macro whose supply pins are on a backside layer and
# covered by an obstruction on the backside layer the grid connects them to
source "helpers.tcl"

read_lef backside_data/backside_macro.lef
read_def backside_data/backside_macro.def

add_global_connection -net vdd -pin_pattern "^vdd$" -power
add_global_connection -net vss -pin_pattern "^vss$" -ground

set_voltage_domain -power vdd -ground vss

define_pdn_grid -name {grid} -voltage_domains {CORE}
add_pdn_stripe -grid {grid} -layer {B2} -width {0.4} -spacing {0.4} -pitch {2.4} -offset {0.4}

define_pdn_grid -macro -name {macro} -instances {u_blocked} -voltage_domains {CORE}
add_pdn_connect -grid {macro} -layers {B1 B2}

catch { pdngen } err
puts $err
