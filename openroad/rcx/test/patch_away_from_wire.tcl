# A patch whose origin is not a vertex of the route stays on a path of its
# own. It must add no node to the extracted net.
source helpers.tcl

read_lef Nangate45/Nangate45.lef
read_def patch_away_from_wire.def

define_process_corner -ext_model_index 0 X
set_extraction_rules_file 45_patterns.rules
extract_parasitics -max_res 0 -coupling_threshold 0.1

set spef_file [make_result_file patch_away_from_wire.spef]
write_spef $spef_file

diff_files patch_away_from_wire.spefok $spef_file "^\\*(DATE|VERSION)"
