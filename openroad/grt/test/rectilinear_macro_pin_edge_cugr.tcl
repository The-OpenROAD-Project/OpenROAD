# rectilinear_macro_pin_edge with CUGR and DRT access points.
source "helpers.tcl"
read_lef "Nangate45/Nangate45.lef"
read_lef "rectilinear_macro_pin_edge.lef"
read_def "rectilinear_macro_pin_edge_cugr.def"
make_tracks

set_routing_layers -signal metal2-metal4

set guide_file [make_result_file rectilinear_macro_pin_edge_cugr.guide]

pin_access -verbose 0
global_route -use_cugr -verbose

write_guides $guide_file

diff_files rectilinear_macro_pin_edge_cugr.guideok $guide_file
