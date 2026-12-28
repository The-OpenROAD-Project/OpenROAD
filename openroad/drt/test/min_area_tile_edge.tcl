# The check runs in tiles of 7 x 7 gcells. The wire of n1 is shorter than the
# minimum area allows and is centered on the edge between two tiles. Its
# layer's DRC margin must hold it whole in one tile, or neither checks it.
source "helpers.tcl"
read_lef sky130hd/sky130hd.tlef
read_def min_area_tile_edge.def
set drc_file [make_result_file min_area_tile_edge.drc]
drt::check_drc -output_file $drc_file
diff_files $drc_file min_area_tile_edge.drcok
