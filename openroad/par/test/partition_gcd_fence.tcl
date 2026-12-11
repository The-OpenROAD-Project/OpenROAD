# Partition gcd with a fence that contains every instance
source "helpers.tcl"
source flow_helpers.tcl

read_liberty "Nangate45/Nangate45_typ.lib"
read_lef Nangate45/Nangate45.lef
read_verilog gcd.v
link_design gcd

read_sdc gcd_nangate45.sdc

set part_file [make_result_file partition_gcd_fence.part]

triton_part_design -solution_file $part_file \
  -fence_flag true \
  -fence_lx -10 -fence_ly -10 -fence_ux 10 -fence_uy 10

# The fence bounds are appended to the solution file name
diff_files partition_gcd_fence.partok "${part_file}.lx_-10.ly_-10.ux_10.uy_10"
