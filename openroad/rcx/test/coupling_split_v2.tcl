source helpers.tcl

read_lef sky130hs/sky130hs.tlef
read_def coupling_split_v2.def

get_model_corners -ext_model_file rcx_v2/data/3corners.rcx.model
define_rcx_corners -corner_list "max typ min"
set_extraction_rules_file rcx_v2/data/3corners.rcx.model
extract_parasitics -max_res 0 -coupling_threshold 0.001 -version 2.0 \
  -skip_over_cell

set spef_file [make_result_file coupling_split_v2.spef]
write_spef -coordinates $spef_file

diff_files coupling_split_v2.spefok $spef_file "^\\*(DATE|VERSION)"
