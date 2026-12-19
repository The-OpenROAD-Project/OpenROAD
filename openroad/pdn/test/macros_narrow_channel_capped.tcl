# test for a repair strap that is cut short inside the followpin it connects to
#
# The two lower macros leave a narrow channel that no core metal4 strap falls
# in, and the macro above caps it.  The repair strap placed in the channel is
# cut short of the cap's halo, which leaves its end 0.02 um across the top
# followpin of the channel: too little for a via.  The strap has to be extended
# over the followpin, or the via is ripped up (PDN-0195) and that followpin is
# left floating.
source "helpers.tcl"

set test_name macros_narrow_channel_capped

read_lef Nangate45/Nangate45.lef
read_lef nangate_macros/fakeram45_64x32.lef
read_lef nangate_macros/fakeram45_256x16.lef

read_def ${test_name}.def

add_global_connection -net VDD -pin_pattern {^VDD$} -power
add_global_connection -net VSS -pin_pattern {^VSS$} -ground

set_voltage_domain -power VDD -ground VSS

define_pdn_grid -name "Core"
add_pdn_stripe -layer metal1 -width 0.17 -followpins
add_pdn_stripe -layer metal4 -width 0.48 -pitch 56.0 -offset 2.0
add_pdn_stripe -layer metal7 -width 1.40 -pitch 30.0 -offset 2.0

add_pdn_connect -layers {metal1 metal4}
add_pdn_connect -layers {metal4 metal7}

define_pdn_grid -macro -name "sram" -orient {R0 R180 MX MY} \
  -halo {2.0 2.0 2.0 2.0} -default
add_pdn_stripe -grid "sram" -layer metal5 -width 0.93 -pitch 10.0 -offset 2.0
add_pdn_stripe -grid "sram" -layer metal6 -width 0.93 -pitch 10.0 -offset 2.0

add_pdn_connect -grid "sram" -layers {metal4 metal5}
add_pdn_connect -grid "sram" -layers {metal5 metal6}
add_pdn_connect -grid "sram" -layers {metal6 metal7}

pdngen

check_power_grid -net VDD -floorplanning -dont_require_terminals
check_power_grid -net VSS -floorplanning -dont_require_terminals

set def_file [make_result_file ${test_name}.def]
write_def $def_file
diff_files ${test_name}.defok $def_file
