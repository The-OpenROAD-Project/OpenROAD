# Test if a flat cluster with too many macros can be partitioned when the
# number of macros is odd, i.e., when the macros cannot be divided in half.
source "helpers.tcl"

read_lef Nangate45/Nangate45.lef
read_lef testcases/macro_only.lef

read_verilog testcases/partition_macros.v
link_design partition_macros

initialize_floorplan -die_area "0 0 400 400" \
  -core_area "10 10 390 390" \
  -site FreePDK45_38x28_10R_NP_162NW_34O

# Tracks must exist otherwise the snapper will fail.
make_tracks

# The design has 4 std cells and 3 macros.
rtl_macro_placer -max_num_inst 6 \
  -min_num_inst 2 \
  -max_num_macro 2 \
  -min_num_macro 1
