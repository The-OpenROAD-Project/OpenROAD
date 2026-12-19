# With a one-row endcap the minimum row stack is 3 rows (endcap, cell row,
# endcap): the 3-row gap below the macro is kept and the 2-row gap above it is
# cut.
source "helpers.tcl"
read_lef Nangate45/Nangate45_tech.lef
read_lef Nangate45/Nangate45_stdcell.lef
read_lef Nangate45/fakeram45_64x7.lef
read_def cut_rows_narrow_gap_endcap.def

cut_rows -endcap_master "TAPCELL_X1" -halo_width_x 0 -halo_width_y 0

set def_file [make_result_file cut_rows_narrow_gap_endcap.def]
write_def $def_file
diff_files cut_rows_narrow_gap_endcap.defok $def_file
