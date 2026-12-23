# The std cells at the target utilization plus the macros with the min channel
# around them do not fit in the floorplan.
source "helpers.tcl"

read_lef "./Nangate45/Nangate45.lef"
read_lef "./testcases/macro_only.lef"

read_def "./testcases/io_constraints1.def"

catch { check_macro_placement -min_channel_size {40 20} }
