# Regression test for https://github.com/The-OpenROAD-Project/OpenROAD/issues/12631
# Clock tree driving combinational loops (ring oscillators closed through muxes
# and a single-gate self-loop) plus a reconvergent acyclic clock DAG must
# terminate cleanly in both classic and useful-skew latency balancing.
source "helpers.tcl"
source Nangate45/Nangate45.vars

read_liberty $liberty_file
read_lef Nangate45/Nangate45.lef

proc place_inst { inst x_um y_um dbu } {
  $inst setLocation [expr { int($x_um * $dbu) }] [expr { int($y_um * $dbu) }]
  $inst setPlacementStatus PLACED
}

set db [ord::get_db]
set tech [ord::get_db_tech]
set chip [odb::dbChip_create $db $tech]
set block [odb::dbBlock_create $chip "combinational_clock_loop"]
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
set mux_m [$db findMaster "MUX2_X1"]
set inv_m [$db findMaster "INV_X1"]
set buf_m [$db findMaster "BUF_X1"]
set and_m [$db findMaster "AND2_X1"]
set dff [$db findMaster "DFF_X1"]

# Ring 1: 3-inverter loop closed through MUX2_X1 with no generated/nested clock.
set ring_clk [odb::dbNet_create $block "ring_clk"]
set mux1 [odb::dbInst_create $block $mux_m "u_ring_mux"]
place_inst $mux1 20 80 $dbu
[$mux1 findITerm "B"] connect $clk
[$mux1 findITerm "S"] connect $sel
[$mux1 findITerm "Z"] connect $ring_clk
set prev $ring_clk
for { set i 0 } { $i < 3 } { incr i } {
  set inv [odb::dbInst_create $block $inv_m "u_dl_$i"]
  place_inst $inv [expr { 30 + $i * 10 }] 80 $dbu
  [$inv findITerm "A"] connect $prev
  set nxt [odb::dbNet_create $block "dl_$i"]
  [$inv findITerm "ZN"] connect $nxt
  set prev $nxt
}
[$mux1 findITerm "A"] connect $prev

# Ring 2: 3-inverter loop closed through MUX2_X1 with a nested SDC clock on Z.
set ring2_clk [odb::dbNet_create $block "ring2_clk"]
set mux2 [odb::dbInst_create $block $mux_m "u_ring2_mux"]
place_inst $mux2 20 96 $dbu
[$mux2 findITerm "B"] connect $clk
[$mux2 findITerm "S"] connect $sel
[$mux2 findITerm "Z"] connect $ring2_clk
set prev $ring2_clk
for { set i 0 } { $i < 3 } { incr i } {
  set inv [odb::dbInst_create $block $inv_m "u_dl2_$i"]
  place_inst $inv [expr { 30 + $i * 10 }] 96 $dbu
  [$inv findITerm "A"] connect $prev
  set nxt [odb::dbNet_create $block "dl2_$i"]
  [$inv findITerm "ZN"] connect $nxt
  set prev $nxt
}
[$mux2 findITerm "A"] connect $prev

# Single-gate self-loop driven by clk.
set self_net [odb::dbNet_create $block "self_net"]
set self_gate [odb::dbInst_create $block $and_m "u_self"]
place_inst $self_gate 20 112 $dbu
[$self_gate findITerm "A1"] connect $clk
[$self_gate findITerm "A2"] connect $self_net
[$self_gate findITerm "ZN"] connect $self_net

# Reconvergent acyclic clock DAG (both branches share the downstream flop).
set dag_a [odb::dbNet_create $block "dag_a"]
set dag_b [odb::dbNet_create $block "dag_b"]
set dag_out [odb::dbNet_create $block "dag_out"]
set b_a [odb::dbInst_create $block $buf_m "u_dag_a"]
set b_b [odb::dbInst_create $block $buf_m "u_dag_b"]
set m_d [odb::dbInst_create $block $mux_m "u_dag_mux"]
place_inst $b_a 90 80 $dbu
place_inst $b_b 90 96 $dbu
place_inst $m_d 110 88 $dbu
[$b_a findITerm "A"] connect $clk
[$b_a findITerm "Z"] connect $dag_a
[$b_b findITerm "A"] connect $clk
[$b_b findITerm "Z"] connect $dag_b
[$m_d findITerm "A"] connect $dag_a
[$m_d findITerm "B"] connect $dag_b
[$m_d findITerm "S"] connect $sel
[$m_d findITerm "Z"] connect $dag_out

# Register sinks on clk, ring_clk, ring2_clk, and dag_out.
for { set i 0 } { $i < 8 } { incr i } {
  set r [odb::dbInst_create $block $dff "r_$i"]
  place_inst $r [expr { 20 + $i * 15 }] 20 $dbu
  [$r findITerm "CK"] connect $clk
  set d [odb::dbNet_create $block "d_$i"]
  [$r findITerm "Q"] connect $d
  [$r findITerm "D"] connect $d
}
set rsel [odb::dbInst_create $block $dff "u_sel"]
place_inst $rsel 70 80 $dbu
[$rsel findITerm "CK"] connect $ring_clk
[$rsel findITerm "Q"] connect $sel
[$rsel findITerm "D"] connect $sel

set r2 [odb::dbInst_create $block $dff "u_r2"]
place_inst $r2 70 96 $dbu
[$r2 findITerm "CK"] connect $ring2_clk
set d2 [odb::dbNet_create $block "d_r2"]
[$r2 findITerm "Q"] connect $d2
[$r2 findITerm "D"] connect $d2

set rdag [odb::dbInst_create $block $dff "u_rdag"]
place_inst $rdag 130 88 $dbu
[$rdag findITerm "CK"] connect $dag_out
set ddag [odb::dbNet_create $block "d_dag"]
[$rdag findITerm "Q"] connect $ddag
[$rdag findITerm "D"] connect $ddag

ord::design_created

initialize_floorplan -die_area { 0 0 200 140 } -core_area { 0 0 200 140 } -site $site
source $tracks_file
source Nangate45/Nangate45.rc
create_clock -name clk -period 10.0 [get_ports clk]
create_clock -name ring2 -period 4.0 [get_pins u_ring2_mux/Z]
set_clock_groups -asynchronous -group { clk } -group { ring2 }
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk
estimate_parasitics -placement

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3 \
  -sink_clustering_size 4 -sink_clustering_max_diameter 60

# -useful_skew runs both classic (computeSinkArrivalRecur) and useful-skew
# (buildGraph) latency balancing passes.
tee -quiet -variable cts_log {
  clock_tree_synthesis -clk_nets clk -sink_clustering_enable -useful_skew
}

check "classic latency balancing terminated with combinational loops" \
  { regexp {CTS-0033} $cts_log } 1
check "useful-skew latency balancing terminated with combinational loops" \
  { regexp {CTS-0544} $cts_log } 1

exit_summary
