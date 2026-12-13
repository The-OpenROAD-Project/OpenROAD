# Verify clock_tree_synthesis -useful_skew realizes the resizer's per-register
# skew targets on a clock tree without macros, where a clock gate is a sink of
# the root register tree.
#
# The design uses the register pipelines of useful_skew.tcl:
# r1 -> (long buffer chain) -> r2 -> r3, where the r1->r2 stage is
# setup-critical and the r2->r3 stage is loose. Unlike useful_skew.tcl, there
# is no macro, and r2 is clocked through a clock gate (icg). With
# -sink_clustering_enable, the gate fits in one sink cluster and becomes a
# sink of the root register tree, so CTS builds a single root tree with no
# child trees. The useful-skew pass must still insert delay buffers on it.
#
# The test prints the delay buffer count and WNS/TNS with the ideal clock and
# with the useful-skew clock tree. The clock gate delay alone already shifts
# r2's clock a little, so the slack values, not just their sign of change,
# show whether the useful-skew targets were realized.
source "helpers.tcl"
source Nangate45/Nangate45.vars

read_liberty $liberty_file
read_lef Nangate45/Nangate45.lef

set num_chains 8
set chain_len 16
set clk_period 0.30
set row_pitch 6

set db [ord::get_db]
set tech [ord::get_db_tech]
set chip [odb::dbChip_create $db $tech]
set block [odb::dbBlock_create $chip "useful_skew_clock_gate_top"]
$block setDefUnits 2000
set dbu [$tech getDbUnitsPerMicron]

set dff [$db findMaster "DFF_X1"]
set buf [$db findMaster "BUF_X1"]
set icg_master [$db findMaster "CLKGATE_X1"]

# Clock input port/net.
set clk [odb::dbNet_create $block "clk"]
$clk setSigType CLOCK
set clk_bterm [odb::dbBTerm_create $clk "clk"]
$clk_bterm setSigType CLOCK
$clk_bterm setIoType INPUT
set clk_bpin [odb::dbBPin_create $clk_bterm]
$clk_bpin setPlacementStatus PLACED
odb::dbBox_create $clk_bpin [$tech findLayer "metal5"] 0 0 2000 2000

proc place_inst { inst x_um y_um dbu } {
  $inst setLocation [expr int($x_um * $dbu)] [expr int($y_um * $dbu)]
  $inst setPlacementStatus PLACED
}

# Clock gate for the r2 registers. Its enable comes from register ren, whose
# output loops back to its own input.
set icg [odb::dbInst_create $block $icg_master "icg"]
place_inst $icg 180 24 $dbu
set gclk [odb::dbNet_create $block "gclk"]
$gclk setSigType CLOCK
[$icg findITerm "CK"] connect $clk
[$icg findITerm "GCK"] connect $gclk
set ren [odb::dbInst_create $block $dff "ren"]
place_inst $ren 170 24 $dbu
[$ren findITerm "CK"] connect $clk
set en [odb::dbNet_create $block "en"]
[$ren findITerm "Q"] connect $en
[$ren findITerm "D"] connect $en
[$icg findITerm "E"] connect $en

# Register pipelines with an asymmetric (tight r1->r2, loose r2->r3) slack.
for { set c 0 } { $c < $num_chains } { incr c } {
  set yy [expr 2 + $c * $row_pitch]
  set r1 [odb::dbInst_create $block $dff "r1_$c"]
  set r2 [odb::dbInst_create $block $dff "r2_$c"]
  set r3 [odb::dbInst_create $block $dff "r3_$c"]
  place_inst $r1 10 $yy $dbu
  place_inst $r2 185 $yy $dbu
  place_inst $r3 192 $yy $dbu
  [$r1 findITerm "CK"] connect $clk
  [$r2 findITerm "CK"] connect $gclk
  [$r3 findITerm "CK"] connect $clk

  # Tight stage: r1.Q -> chain of buffers -> r2.D
  set prev [$r1 findITerm "Q"]
  for { set i 0 } { $i < $chain_len } { incr i } {
    set b [odb::dbInst_create $block $buf "u_${c}_$i"]
    place_inst $b [expr 20 + $i * 10] $yy $dbu
    set net [odb::dbNet_create $block "s1_${c}_$i"]
    $prev connect $net
    [$b findITerm "A"] connect $net
    set prev [$b findITerm "Z"]
  }
  set net [odb::dbNet_create $block "s1l_$c"]
  $prev connect $net
  [$r2 findITerm "D"] connect $net

  # Loose stage: r2.Q -> r3.D
  set net [odb::dbNet_create $block "s2_$c"]
  [$r2 findITerm "Q"] connect $net
  [$r3 findITerm "D"] connect $net
}

ord::design_created

set die_h [expr 4 + $num_chains * $row_pitch + 80]
initialize_floorplan \
  -die_area [list 0 0 200 $die_h] \
  -core_area [list 0 0 200 $die_h] \
  -site $site
source $tracks_file

source Nangate45/Nangate45.rc
create_clock -name clk -period $clk_period clk
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk
estimate_parasitics -placement

# Baseline timing with the ideal clock (before the useful-skew tree).
set wns_base [sta::worst_slack -max]
set tns_base [sta::total_negative_slack -max]

set_cts_config -root_buf CLKBUF_X3 \
  -buf_list CLKBUF_X3 \
  -sink_clustering_size 8 \
  -sink_clustering_max_diameter 60

clock_tree_synthesis -sink_clustering_enable -useful_skew

# Timing with the realized useful-skew clock tree.
set_propagated_clock [all_clocks]
estimate_parasitics -placement
set wns_skew [sta::worst_slack -max]
set tns_skew [sta::total_negative_slack -max]

# Delay buffers inserted by latency balancing (the delaybuf prefix).
set num_delay_buffers 0
foreach inst [$block getInsts] {
  if { [string match "delaybuf_*" [$inst getName]] } {
    incr num_delay_buffers
  }
}
puts "Delay buffers: $num_delay_buffers"

# Setup slack before and after realizing the useful-skew targets.
puts [format "Ideal clock: WNS %.3f TNS %.3f" $wns_base $tns_base]
puts [format "Useful skew clock: WNS %.3f TNS %.3f" $wns_skew $tns_skew]

# The delay for the gated registers is inserted in front of the clock gate,
# which also delays the gate's clock pin and tightens the hold check on its
# enable. Record the worst hold endpoint so the golden shows this side effect.
report_checks -path_delay min -format end -digits 3
