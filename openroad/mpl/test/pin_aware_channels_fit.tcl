# A min channel that does not fit around the macros fits when trimmed based on
# the pin locations of the macros.
source "helpers.tcl"

read_lef "./Nangate45/Nangate45.lef"
read_lef "./testcases/macro_only.lef"

read_def "./testcases/io_constraints1.def"

check_macro_placement -min_channel_size {40 20} -pin_aware_channels
