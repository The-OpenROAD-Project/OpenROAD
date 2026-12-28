source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_lef Nangate45/fake_macros.lef
read_lef edge_spacing.lef
read_def multi_height_rows.def
set_debug_level DPL negotiation_check 1
detailed_placement
filler_placement FILL*
check_placement

set def_file [make_result_file edge_spacing.def]
write_def $def_file
diff_files $def_file edge_spacing.defok
