# repair_timing -setup -pnr_aware on asap7 gcd, placed at 89% utilization
# with real cells rather than packing taps. Reports where each added cell lands
# before legalization, then checks that the design still legalizes. Only the
# moves that add cells run.
source "pnr_aware_helpers.tcl"
source asap7/asap7.vars
read_liberty asap7/asap7sc7p5t_AO_RVT_FF_nldm_211120.lib.gz
read_liberty asap7/asap7sc7p5t_INVBUF_RVT_FF_nldm_220122.lib.gz
read_liberty asap7/asap7sc7p5t_OA_RVT_FF_nldm_211120.lib.gz
read_liberty asap7/asap7sc7p5t_SIMPLE_RVT_FF_nldm_211120.lib.gz
read_liberty asap7/asap7sc7p5t_SEQ_RVT_FF_nldm_220123.lib
read_lef asap7/asap7_tech_1x_201209.lef
read_lef asap7/asap7sc7p5t_28_R_1x_220121a.lef
read_lef asap7/asap7sc7p5t_28_L_1x_220121a.lef
read_lef asap7/asap7sc7p5t_28_SL_1x_220121a.lef
read_def gcd_asap7_dense.def

# Looser than the 220ps in gcd.sdc.
create_clock -name core_clock -period 350 [get_ports clk]
set_input_delay 70 -clock core_clock [all_inputs -no_clocks]
set_output_delay 70 -clock core_clock [all_outputs]

# setRC.tcl sets the wire RC; set_wire_rc would override it.
source asap7/setRC.tcl
set_routing_layers -signal M2-M7

# Congestion is expected at this utilization.
global_route -allow_congestion
estimate_parasitics -global_routing
report_worst_slack -max

set before [snapshot_insts]

set_debug_level RSZ pnr_aware 1

repair_timing -setup -pnr_aware -sequence "buffer split" -skip_last_gasp

set_debug_level RSZ pnr_aware 0

report_worst_slack -max

report_insertion_legality $before

detailed_placement
check_placement
