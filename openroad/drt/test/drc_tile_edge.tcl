# The check runs in tiles of 7 x 7 gcells. The wire of n1 starts just above
# the area the lower tile loads, and only its patch reaches into that area.
# The lower tile sees the patch on its own, narrower than the minimum width.
# The design is clean, so no violation is reported.
source "helpers.tcl"
read_lef Nangate45/Nangate45_tech.lef
read_def drc_tile_edge.def
set drc_file [make_result_file drc_tile_edge.drc]
drt::check_drc -output_file $drc_file
diff_files $drc_file drc_tile_edge.drcok
