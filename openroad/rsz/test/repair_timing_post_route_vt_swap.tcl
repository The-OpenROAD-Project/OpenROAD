# Post-detailed-route repair_timing -setup -sequence vt_swap preserves detailed
# wires under both SPEF parasitics (read after global-routing estimation) and
# global-routing parasitics.
source "helpers.tcl"
suppress_message STA 1212

foreach lib {
  asap7/asap7sc7p5t_AO_RVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_INVBUF_RVT_FF_nldm_220122.lib.gz
  asap7/asap7sc7p5t_OA_RVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_SIMPLE_RVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_SEQ_RVT_FF_nldm_220123.lib
  asap7/asap7sc7p5t_AO_LVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_INVBUF_LVT_FF_nldm_220122.lib.gz
  asap7/asap7sc7p5t_OA_LVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_SIMPLE_LVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_SEQ_LVT_FF_nldm_220123.lib
  asap7/asap7sc7p5t_AO_SLVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_INVBUF_SLVT_FF_nldm_220122.lib.gz
  asap7/asap7sc7p5t_OA_SLVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_SIMPLE_SLVT_FF_nldm_211120.lib.gz
  asap7/asap7sc7p5t_SEQ_SLVT_FF_nldm_220123.lib
} {
  read_liberty $lib
}

read_lef asap7/asap7_tech_1x_201209.lef
read_lef asap7/asap7sc7p5t_28_R_1x_220121a.lef
read_lef asap7/asap7sc7p5t_28_L_1x_220121a.lef
read_lef asap7/asap7sc7p5t_28_SL_1x_220121a.lef

read_def gcd_asap7_placed.def
read_sdc gcd.sdc
source asap7/setRC.tcl

set_routing_layers -signal M2-M6 -clock M4-M6
pin_access
global_route -congestion_iterations 50
estimate_parasitics -global_routing
detailed_route -no_pin_access -verbose 0

set_extraction_rules_file asap7/rcx_patterns.rules
extract_parasitics
set post_drt_spef [make_result_file repair_timing_post_route_vt_swap.spef]
write_spef $post_drt_spef

proc count_vt_swaps { before_masters } {
  set count 0
  foreach inst [[ord::get_db_block] getInsts] {
    set name [$inst getName]
    if { [dict get $before_masters $name] ne [[$inst getMaster] getName] } {
      incr count
    }
  }
  return $count
}

proc snapshot_masters { } {
  set m [dict create]
  foreach inst [[ord::get_db_block] getInsts] {
    dict set m [$inst getName] [[$inst getMaster] getName]
  }
  return $m
}

check "routed before repair_timing" { design_is_routed } 1

# Case 1: read_spef after estimate_parasitics -global_routing clears stale
# parasitics_src_ and keeps both SPEF parasitics and detailed wires intact.
read_spef $post_drt_spef
check "parasitics source is spef" { est::parasitics_source } spef
check "have_estimated_parasitics cleared after read_spef" {
  est::have_estimated_parasitics
} 0
set before_spef [snapshot_masters]
set wns_before_spef [sta::worst_slack -max]
repair_timing -setup -sequence vt_swap -skip_last_gasp -skip_pin_swap \
  -skip_crit_vt_swap -max_iterations 15
check "vt_swap resized cells under spef" {
  expr { [count_vt_swaps $before_spef] > 0 }
} 1
check "WNS improved under spef" {
  expr { [sta::worst_slack -max] > $wns_before_spef }
} 1
check "design remains routed after spef vt_swap" {
  design_is_routed -verbose
} 1
# Swapped cells must have refreshed pin access so a subsequent
# detailed_route -no_pin_access does not crash on pin_access_idx_ == -1.
detailed_route -no_pin_access -verbose 0
check "design remains routed after spef vt_swap and detailed_route -no_pin_access" {
  design_is_routed -verbose
} 1

# Case 2: global_routing parasitics active (IncrementalGRoute) during post-DRT
# vt_swap preserves all detailed wires.
estimate_parasitics -global_routing
check "parasitics source is global_routing" {
  est::parasitics_source
} global_routing
set before_grt [snapshot_masters]
set wns_before_grt [sta::worst_slack -max]
repair_timing -setup -sequence vt_swap -skip_last_gasp -skip_pin_swap
check "vt_swap resized cells under global_routing" {
  expr { [count_vt_swaps $before_grt] > 0 }
} 1
check "WNS improved under global_routing" {
  expr { [sta::worst_slack -max] > $wns_before_grt }
} 1
check "design remains routed after global_routing vt_swap" {
  design_is_routed -verbose
} 1

exit_summary
