source helpers.tcl

read_lef sky130hs/sky130hs.tlef
read_lef sky130hs/sky130hs_std_cell.lef
read_liberty sky130hs/sky130hs_tt.lib

read_def gcd.def
source sky130hs/sky130hs.rc

define_process_corner -ext_model_index 0 X
set_extraction_rules_file ext_pattern.rules

set_thread_count 1
extract_parasitics -max_res 0 -coupling_threshold 0.1
set spef_1t [make_result_file gcd_parallel_1t.spef]
write_spef $spef_1t

set_thread_count 4
extract_parasitics -max_res 0 -coupling_threshold 0.1
set spef_4t [make_result_file gcd_parallel_4t.spef]
write_spef $spef_4t

diff_files $spef_1t $spef_4t "^\\*(DATE|VERSION)"
diff_files gcd.spefok $spef_4t "^\\*(DATE|VERSION)"
puts "pass"
