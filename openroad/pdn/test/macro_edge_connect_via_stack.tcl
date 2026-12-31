# A macro edge strap may not cross another net's via stack.
#
# The core grid connects the metal1 follow-pins to metal4, so wherever a rail
# meets a metal4 strap of its own net there is a metal1->metal4 stack with
# metal on metal2 and metal3.  The macro's supply pins are on metal3, inside
# that stack, and the macro grid connects them to metal4.  None of them is
# crossed by a core strap, so each is grown east out of the macro to the
# nearest VDD or VSS strap, as macro_edge_connect does on metal5 and metal6.
#
# The core metal4 straps run in VSS/VDD pairs at x = 22.76 and 23.80, and the
# VSS rails are at y = 18.8 and 24.4 next to the macro.  single_port_macro is
# placed at (3 15.5), with three pins:
#
#   VDD  (6 18.5)-(13 19.1)     on the VSS rail at y = 18.8.  Its way to the
#                               VDD strap passes over the VSS strap where that
#                               rail's stack is, and its metal3 would short to
#                               the stack's, so it is not grown.
#   VDD  (10 23.2)-(13 23.6)    between the VDD rail at y = 23.0 and the VSS
#                               rail at y = 24.4.  It passes over the VSS strap
#                               between that strap's stacks and connects: the
#                               check stops only a strap that hits a stack, not
#                               every strap that crosses the other net.
#   VSS  (3 21.3)-(13 21.9)     crossed by the VSS strap at x = 2.76, so it is
#                               connected by a via and nothing is grown.
#
# The golden holds exactly one metal3 stripe, for the pin at y = 23.2.
source "helpers.tcl"

read_lef Nangate45/Nangate45.lef
read_lef nangate_edge_via_stack/edge_macros.lef
read_def nangate_edge_via_stack/floorplan_single_port.def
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

set def_file [make_result_file macro_edge_connect_via_stack.def]
write_def $def_file
diff_files macro_edge_connect_via_stack.defok $def_file

check_power_grid -net VDD
check_power_grid -net VSS
