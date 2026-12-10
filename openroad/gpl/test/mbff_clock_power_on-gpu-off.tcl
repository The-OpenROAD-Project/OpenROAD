# --config=gpu build with ENABLE_GPU=0 and no visible CUDA device:
# cluster_flops must stop with GPL-0337, not a raw Kokkos/CUDA error.
source helpers.tcl

read_lef ./asap7/asap7_tech_1x_201209.lef
read_lef ./SingleBit/asap7sc7p5t_28_L_1x_220121a.lef
read_liberty ./SingleBit/asap7sc7p5t_SEQ_LVT_TT_nldm_220123.lib
read_lef ./2BitTrayH2/asap7sc7p5t_DFFHQNV2X.lef
read_liberty ./2BitTrayH2/asap7sc7p5t_DFFHQNV2X_LVT_TT_nldm_FAKE.lib
read_lef ./4BitTrayH4/asap7sc7p5t_DFFHQNV4X.lef
read_liberty ./4BitTrayH4/asap7sc7p5t_DFFHQNV4X_LVT_TT_nldm_FAKE.lib

read_verilog ./mbff_hier.v
link_design -hier mbff_hier

set block [ord::get_db_block]
set dbu [$block getDbUnitsPerMicron]
set i 0
foreach inst [$block getInsts] {
  set x [expr 2 * $dbu + ($i % 4) * 2 * $dbu]
  set y [expr 2 * $dbu + ($i / 4) * 2 * $dbu]
  $inst setLocation $x $y
  $inst setPlacementStatus PLACED
  incr i
}

create_clock -name clk -period 1000 [get_ports clk1]

cluster_flops -tray_weight 8.0 -timing_weight 0.0 \
  -max_split_size -1 -num_paths 0 -clock_power_weight 3.0
