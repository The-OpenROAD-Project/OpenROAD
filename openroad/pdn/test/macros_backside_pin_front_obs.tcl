# test for a macro whose supply pins are on a backside layer and covered by
# front-side obstructions: the grid reaches the pins from the backside, so
# the front-side obstructions do not block them
source "helpers.tcl"

read_lef backside_data/backside_macro.lef
read_def backside_data/backside_macro.def

add_global_connection -net vdd -pin_pattern "^vdd$" -power
add_global_connection -net vss -pin_pattern "^vss$" -ground

set_voltage_domain -power vdd -ground vss

define_pdn_grid -name {grid} -voltage_domains {CORE}
add_pdn_stripe -grid {grid} -layer {B2} -width {0.4} -spacing {0.4} -pitch {2.4} -offset {0.4}

define_pdn_grid -macro -name {macro} -instances {u_macro} -voltage_domains {CORE}
add_pdn_connect -grid {macro} -layers {B1 B2}

pdngen

set def_file [make_result_file macros_backside_pin_front_obs.def]
write_def $def_file
diff_files macros_backside_pin_front_obs.defok $def_file
