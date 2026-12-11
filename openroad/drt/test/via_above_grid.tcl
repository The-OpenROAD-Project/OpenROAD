# A via stack to a pin above the top routing layer, just outside the route box
# of the worker beside it. top_level_term.def with the pin moved.
source "helpers.tcl"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_def "via_above_grid.def"
read_guides "via_above_grid.guide"

set def_file [make_result_file via_above_grid.def]

set_routing_layers -signal met1-met3
detailed_route -verbose 0

write_def $def_file
diff_files via_above_grid.defok $def_file
