# -repair_pdn_vias with a layer that isn't in the tech warns and leaves the
# PDN vias alone.
source "helpers.tcl"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_def "top_level_term.def"
read_guides "top_level_term.guide"

set_routing_layers -signal met1-met3
detailed_route -repair_pdn_vias no_such_layer -verbose 0
