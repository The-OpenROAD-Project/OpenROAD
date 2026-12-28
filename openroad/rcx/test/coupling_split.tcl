source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def coupling_split.def

define_process_corner -ext_model_index 0 X
set_extraction_rules_file Nangate45/Nangate45.rcx_rules
extract_parasitics

set spef_file [make_result_file coupling_split.spef]
write_spef -coordinates $spef_file

diff_files coupling_split.spefok $spef_file "^\\*(DATE|VERSION)"
