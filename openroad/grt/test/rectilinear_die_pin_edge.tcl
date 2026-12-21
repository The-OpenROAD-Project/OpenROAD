# Ports on the inner edges of an L-shaped die connect on their edge's layer.
source "helpers.tcl"
read_lef "Nangate45/Nangate45.lef"
read_def "rectilinear_die_pin_edge.def"
make_tracks

set_routing_layers -signal metal2-metal4

set guide_file [make_result_file rectilinear_die_pin_edge.guide]

global_route -verbose

write_guides $guide_file

diff_files rectilinear_die_pin_edge.guideok $guide_file
