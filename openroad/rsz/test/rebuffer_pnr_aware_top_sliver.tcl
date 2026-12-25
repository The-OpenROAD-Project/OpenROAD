# -pnr_aware rebuffering from a pin in a GCell holding no row origin.
source "pnr_aware_helpers.tcl"
read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef
read_def repair_setup1.def
# The top row starts at 1139.6 and the GCell above it at 1140.0.
initialize_floorplan -die_area "0 0 40 1200" -core_area "0 0 40 1141.0" \
  -site FreePDK45_38x28_10R_NP_162NW_34O

source Nangate45/Nangate45.vars
source Nangate45/Nangate45.rc
source $tracks_file

create_clock -period 0.3 clk
set_propagated_clock clk

# The driver and some of its loads in the top row.
set block [ord::get_db_block]
set top_row [ord::microns_to_dbu 1139.6]
foreach {name x} {r1 5 r12 10 r3 15 r4 20 r5 25} {
  [$block findInst $name] setLocation [ord::microns_to_dbu $x] $top_row
}
detailed_placement

set_wire_rc -layer metal3
set_routing_layers -signal metal2-metal4

# Starves the GCell rows from 1131.45 to 1140.0.
set pnr::layers {metal2 metal3 metal4}
foreach layer $pnr::layers {
  set_global_routing_region_adjustment {0 1131.45 40 1139.99} \
    -layer $layer -adjustment 0.9
}
set pnr::starved [list [list [ord::microns_to_dbu 1131.45] \
  [ord::microns_to_dbu 1140.0]]]

global_route -allow_congestion
estimate_parasitics -global_routing
congestion_init

set before [snapshot_insts]
rsz::set_pnr_aware 1
rsz::rebuffer_net [get_pins r1/Q]

rsz::report_pnr_siting
report_insertions $before
