# Pins on the notch of an L-shaped macro are entered from the notch.
source "helpers.tcl"
read_lef "Nangate45/Nangate45.lef"
read_lef "rectilinear_macro_pin_edge.lef"
read_def "rectilinear_macro_pin_edge.def"
make_tracks

set_routing_layers -signal metal2-metal4

set guide_file [make_result_file rectilinear_macro_pin_edge.guide]

global_route -verbose

write_guides $guide_file

diff_files rectilinear_macro_pin_edge.guideok $guide_file
