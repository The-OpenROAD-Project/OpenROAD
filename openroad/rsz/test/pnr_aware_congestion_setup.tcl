# Setup shared by the repair_setup_pnr_aware tests: gcd packed to 90% (or to
# `pack_percent`, when set), with one GCell row in four of the core starved of
# routing resources. Sets `before` for report_after.
source "pnr_aware_helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def gcd_nangate45_placed.def

source Nangate45/Nangate45.vars
source Nangate45/Nangate45.rc
source $tracks_file

create_clock -period 0.45 clk
set_propagated_clock clk

detailed_placement

pack_core [expr { [info exists pack_percent] ? $pack_percent : 90 }]

set_wire_rc -layer metal3
# Three layers: enough demand per layer for starving to read as congestion.
set_routing_layers -signal metal2-metal4

# One row in four of the 2.85um GCells global_route makes here.
starve_bands 1 4 2.85 {metal2 metal3 metal4}

# The starved bands are meant to overflow.
global_route -allow_congestion
estimate_parasitics -global_routing

congestion_init
report_core_congestion
report_worst_slack -max

set before [snapshot_insts]

# Level 1 logs each committed buffer.
set_debug_level RSZ pnr_aware 1
rsz::reset_pnr_stats
