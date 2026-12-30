# Supply ports drawn as two touching rectangles, one crossed by a strap and
# one not.
#
# The grid is the one in macro_edge_connect_via_stack: core metal1 follow-pins
# connected to metal4 straps in VSS/VDD pairs at x = 2.76 and 3.80, and again
# at x = 22.76 and 23.80, and a macro grid connecting the metal3 pins to
# metal4.  split_port_macro is placed at (3 15.5) and has two VDD ports, each
# drawn as two rectangles:
#
#   (3 17.5)-(6 19.1)     crossed by the VDD strap at x = 3.80, so a via
#   (6 18.5)-(13 19.1)    connects the first.  The second runs to the east
#                         wall and nothing crosses it.  Growing it east to the
#                         VDD strap at x = 23.80 would pass over the VSS strap
#                         where the VSS rail at y = 18.8 has its
#                         metal1->metal4 stack, and short to that stack's
#                         metal3.
#   (3 22.6)-(6 24.2)     the same, except that the way east from the second
#   (6 23.2)-(13 23.6)    rectangle is clear: it passes over the VSS strap
#                         between that strap's stacks, as the pin that connects
#                         in macro_edge_connect_via_stack does.
#
# The rectangles of a port are one piece of metal, so the via on the first
# rectangle of each port connects the whole port and nothing is grown out of
# the second.  The golden holds no metal3 stripe, and both nets pass
# check_power_grid.
source "helpers.tcl"

read_lef Nangate45/Nangate45.lef
read_lef nangate_edge_via_stack/edge_macros.lef
read_def nangate_edge_via_stack/floorplan_split_port.def
cut_rows -halo_width_x 1 -halo_width_y 1

add_global_connection -net VDD -pin_pattern {^VDD$} -power
add_global_connection -net VSS -pin_pattern {^VSS$} -ground

set_voltage_domain -power VDD -ground VSS

define_pdn_grid -name "Core" -pins {metal4}
add_pdn_stripe -followpins -layer metal1 -width 0.17
add_pdn_stripe -layer metal4 -width 0.48 -spacing 0.56 -pitch 20.0 -offset 1.0 \
  -starts_with GROUND
add_pdn_connect -layers {metal1 metal4}

define_pdn_grid -macro -name "edge_pins" -instances u_macro -halo {1 1}
add_pdn_connect -layers {metal3 metal4}

pdngen

set def_file [make_result_file macro_edge_connect_split_port.def]
write_def $def_file
diff_files macro_edge_connect_split_port.defok $def_file

check_power_grid -net VDD
check_power_grid -net VSS
