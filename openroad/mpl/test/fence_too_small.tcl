# The std cells at the target utilization plus the macros with their halos
# do not fit in the global fence.
source "helpers.tcl"

read_lef "./Nangate45/Nangate45.lef"
read_lef "./testcases/macro_only.lef"

read_def "./testcases/io_constraints1.def"

catch { check_macro_placement -fence {0 0 110 110} }
