# Regression test for https://github.com/The-OpenROAD-Project/OpenROAD/issues/12743
# Clock defined on instance input pins whose net has no driver and no port.
# Both classic and useful-skew latency balancing must not dereference a null
# bterm or insert floating delay buffers onto the undriven root net, while
# still balancing each driven subtree.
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
set block [odb::dbBlock_create $chip "undriven_clock_root"]
$block setDefUnits 2000
set dbu [$tech getDbUnitsPerMicron]

# Undriven, portless clock net driving two buffers with asymmetric subtrees.
set clk [odb::dbNet_create $block "clk"]
$clk setSigType CLOCK
set clkg [odb::dbNet_create $block "clkg"]
$clkg setSigType CLOCK
set clkg2 [odb::dbNet_create $block "clkg2"]
$clkg2 setSigType CLOCK

set g [odb::dbInst_create $block [$db findMaster "BUF_X1"] "G"]
place_inst $g 2 0 $dbu
[$g findITerm "A"] connect $clk
[$g findITerm "Z"] connect $clkg

set g2 [odb::dbInst_create $block [$db findMaster "BUF_X1"] "G2"]
place_inst $g2 2 20 $dbu
[$g2 findITerm "A"] connect $clk
[$g2 findITerm "Z"] connect $clkg2

set dff [$db findMaster "DFF_X1"]
for { set c 0 } { $c < 8 } { incr c } {
  set yy [expr { 2 + $c * 6 }]
  set r1 [odb::dbInst_create $block $dff "r1_$c"]
  set r2 [odb::dbInst_create $block $dff "r2_$c"]
  place_inst $r1 10 $yy $dbu
  place_inst $r2 100 $yy $dbu
  [$r1 findITerm "CK"] connect $clkg
  [$r2 findITerm "CK"] connect $clkg
  set net [odb::dbNet_create $block "d_$c"]
  [$r1 findITerm "Q"] connect $net
  [$r2 findITerm "D"] connect $net
}
for { set c 0 } { $c < 4 } { incr c } {
  set r [odb::dbInst_create $block $dff "rb_$c"]
  place_inst $r [expr { 120 + $c * 10 }] 20 $dbu
  [$r findITerm "CK"] connect $clkg2
  set net [odb::dbNet_create $block "db_$c"]
  [$r findITerm "Q"] connect $net
  [$r findITerm "D"] connect $net
}

set macro [odb::dbInst_create $block [$db findMaster "array_tile"] "macro0"]
place_inst $macro 40 54 $dbu
[$macro findITerm "clk"] connect $clkg

ord::design_created

initialize_floorplan -die_area { 0 0 200 132 } -core_area { 0 0 200 132 } -site $site
source $tracks_file
source Nangate45/Nangate45.rc
create_clock -name clk -period 1.0 [list [get_pins G/A] [get_pins G2/A]]
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk
estimate_parasitics -placement

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3 \
  -sink_clustering_size 8 -sink_clustering_max_diameter 60

# -useful_skew executes both pass 1 (classic) and pass 2 (useful skew).
tee -quiet -variable cts_log {
  clock_tree_synthesis -sink_clustering_enable -useful_skew
}

set clk_pins [lsort [lmap it [[$block findNet clk] getITerms] { $it getName }]]

check "classic latency balancing ran on undriven root" \
  { regexp {CTS-0033} $cts_log } 1
check "useful-skew latency balancing ran on undriven root" \
  { regexp {CTS-0544} $cts_log } 1
check "driven subtree received delay buffer for macro-register balancing" \
  { expr { [llength [get_cells -quiet delaybuf_*]] > 0 } } 1
check "undriven root net keeps its original load pins without floating buffers" \
  { expr { $clk_pins eq {G/A G2/A} } } 1

exit_summary
