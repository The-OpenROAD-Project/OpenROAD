# Two vias with different centers are connected only by their overlapping met2
# pads. With all merging disabled, the v2 flow must still join them in the RC
# network instead of leaving the driver disconnected from the load.
source helpers.tcl

read_lef sky130hs/sky130hs.tlef
read_def no_merging_v2.def

extract_parasitics -lef_rc -version 2.0 -no_merge_via_res -max_res 0.0

set spef_file [make_result_file no_merging_v2.spef]
write_spef $spef_file

diff_files no_merging_v2.spefok $spef_file "^\\*(DATE|VERSION)"
