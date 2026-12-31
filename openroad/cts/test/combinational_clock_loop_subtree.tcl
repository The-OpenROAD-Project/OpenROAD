# Regression test for https://github.com/The-OpenROAD-Project/OpenROAD/issues/12631
# Standard SDC-driven CTS (without -clk_nets) where a sub-clock net (ring_clk,
# without its own create_clock) has both a MacroTree and sibling RegisterTree
# and drives a combinational feedback loop closing back onto ring_clk.
# computeAveSinkArrivals must inherit buildGraph's active ancestor nets so the
# loop cannot re-enter ring_clk and fold sibling registers into the macro tree
# average arrival.
source "helpers.tcl"
source Nangate45/Nangate45.vars

read_liberty $liberty_file
read_liberty array_tile_ins_delay.lib
read_lef Nangate45/Nangate45.lef
read_lef array_tile_ins_delay.lef

proc place_inst { inst x_um y_um dbu } {
  $inst setLocation [expr { int($x_um * $dbu) }] [expr { int($y_um * $dbu) }]
  $inst setPlacementStatus PLACED
}

set db [ord::get_db]
set tech [ord::get_db_tech]
set chip [odb::dbChip_create $db $tech]
set block [odb::dbBlock_create $chip "combinational_clock_loop_subtree"]
$block setDefUnits 2000
set dbu [$tech getDbUnitsPerMicron]

set clk [odb::dbNet_create $block "clk"]
$clk setSigType CLOCK
set clk_bterm [odb::dbBTerm_create $clk "clk"]
$clk_bterm setSigType CLOCK
$clk_bterm setIoType INPUT
set clk_bpin [odb::dbBPin_create $clk_bterm]
$clk_bpin setPlacementStatus PLACED
odb::dbBox_create $clk_bpin [$tech findLayer "metal5"] 0 0 2000 2000

set sel [odb::dbNet_create $block "sel"]
set ring_clk [odb::dbNet_create $block "ring_clk"]

set mux [odb::dbInst_create $block [$db findMaster "MUX2_X1"] "u_ring_mux"]
place_inst $mux 20 80 $dbu
[$mux findITerm "B"] connect $clk
[$mux findITerm "S"] connect $sel
[$mux findITerm "Z"] connect $ring_clk

set inv_m [$db findMaster "INV_X1"]
set prev $ring_clk
for { set i 0 } { $i < 3 } { incr i } {
  set inv [odb::dbInst_create $block $inv_m "u_dl_$i"]
  place_inst $inv [expr { 30 + $i * 10 }] 80 $dbu
  [$inv findITerm "A"] connect $prev
  set nxt [odb::dbNet_create $block "dl_$i"]
  [$inv findITerm "ZN"] connect $nxt
  set prev $nxt
}
[$mux findITerm "A"] connect $prev

set dff [$db findMaster "DFF_X1"]
for { set i 0 } { $i < 8 } { incr i } {
  set r [odb::dbInst_create $block $dff "r_$i"]
  place_inst $r [expr { 20 + $i * 15 }] 20 $dbu
  [$r findITerm "CK"] connect $clk
  set d [odb::dbNet_create $block "d_$i"]
  [$r findITerm "Q"] connect $d
  [$r findITerm "D"] connect $d
}
for { set i 0 } { $i < 8 } { incr i } {
  set r [odb::dbInst_create $block $dff "rr_$i"]
  place_inst $r [expr { 20 + $i * 15 }] 40 $dbu
  [$r findITerm "CK"] connect $ring_clk
  set d [odb::dbNet_create $block "dr_$i"]
  [$r findITerm "Q"] connect $d
  [$r findITerm "D"] connect $d
}
set rsel [odb::dbInst_create $block $dff "u_sel"]
place_inst $rsel 70 80 $dbu
[$rsel findITerm "CK"] connect $ring_clk
[$rsel findITerm "Q"] connect $sel
[$rsel findITerm "D"] connect $sel

set macro [odb::dbInst_create $block [$db findMaster "array_tile"] "macro0"]
place_inst $macro 100 100 $dbu
[$macro findITerm "clk"] connect $ring_clk

ord::design_created
initialize_floorplan -die_area { 0 0 220 200 } -core_area { 0 0 220 200 } -site $site
source $tracks_file
source Nangate45/Nangate45.rc
create_clock -name clk -period 10.0 [get_ports clk]
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk
estimate_parasitics -placement

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3 \
  -sink_clustering_size 4 -sink_clustering_max_diameter 60
set_debug_level CTS "insertion delay" 2
tee -quiet -variable cts_log {
  clock_tree_synthesis -sink_clustering_enable
}

set got_macro [regexp {macro tree ring_clk: average sink arrival is ([0-9.eE+-]+)} \
  $cts_log _ macro_avg]
set got_reg [regexp {register tree ring_clk_regs: average sink arrival is ([0-9.eE+-]+)} \
  $cts_log _ reg_avg]

check "macro tree ring_clk average sink arrival was reported" \
  { expr { $got_macro } } 1
check "register tree ring_clk_regs average sink arrival was reported" \
  { expr { $got_reg } } 1
# Without ancestor-net seeding, the feedback loop re-enters ring_clk and folds
# ring_clk_regs into the macro tree average (~1.89e-10 vs ~1.64e-10).
check "macro tree ring_clk average is not inflated by sibling register tree" \
  { expr { $macro_avg < 1.75e-10 && $reg_avg - $macro_avg > 2.0e-11 } } 1

exit_summary
