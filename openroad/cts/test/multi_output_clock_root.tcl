# Regression test for https://github.com/The-OpenROAD-Project/OpenROAD/issues/12740
# Two clocks on the two outputs of a single HA_X1 cell (c1 on CO, c2 on S).
# Useful skew for c2 must insert delay buffers on c2's clock tree, not c1's.
source "helpers.tcl"
source Nangate45/Nangate45.vars

read_liberty $liberty_file
read_liberty array_tile_ins_delay.lib
read_lef Nangate45/Nangate45.lef
read_lef array_tile_ins_delay.lef

set db [ord::get_db]
set tech [ord::get_db_tech]
set chip [odb::dbChip_create $db $tech]
set block [odb::dbBlock_create $chip "multi_output_clock_root"]
$block setDefUnits 2000
set dbu [$tech getDbUnitsPerMicron]

proc place_inst { inst x_um y_um dbu } {
  $inst setLocation [expr { int($x_um * $dbu) }] [expr { int($y_um * $dbu) }]
  $inst setPlacementStatus PLACED
}

set clk [odb::dbNet_create $block "clk"]
$clk setSigType CLOCK
set clk_bterm [odb::dbBTerm_create $clk "clk"]
$clk_bterm setSigType CLOCK
$clk_bterm setIoType INPUT
set clk_bpin [odb::dbBPin_create $clk_bterm]
$clk_bpin setPlacementStatus PLACED
odb::dbBox_create $clk_bpin [$tech findLayer "metal5"] 0 0 2000 2000

set ha [odb::dbInst_create $block [$db findMaster "HA_X1"] "ha"]
place_inst $ha 2 0 $dbu
[$ha findITerm "A"] connect $clk
[$ha findITerm "B"] connect $clk

set c1 [odb::dbNet_create $block "c1"]
$c1 setSigType CLOCK
[$ha findITerm "CO"] connect $c1

set c2 [odb::dbNet_create $block "c2"]
$c2 setSigType CLOCK
[$ha findITerm "S"] connect $c2

set dff [$db findMaster "DFF_X1"]
set buf [$db findMaster "BUF_X1"]

for { set c 0 } { $c < 8 } { incr c } {
  set clk_net [expr { $c < 4 ? $c1 : $c2 }]
  set yy [expr { 2 + $c * 6 }]
  set r1 [odb::dbInst_create $block $dff "r1_$c"]
  set r2 [odb::dbInst_create $block $dff "r2_$c"]
  set r3 [odb::dbInst_create $block $dff "r3_$c"]
  place_inst $r1 10 $yy $dbu
  place_inst $r2 185 $yy $dbu
  place_inst $r3 192 $yy $dbu
  foreach r [list $r1 $r2 $r3] {
    [$r findITerm "CK"] connect $clk_net
  }

  set prev [$r1 findITerm "Q"]
  for { set i 0 } { $i < 16 } { incr i } {
    set b [odb::dbInst_create $block $buf "u_${c}_$i"]
    place_inst $b [expr { 20 + $i * 10 }] $yy $dbu
    set net [odb::dbNet_create $block "s1_${c}_$i"]
    $prev connect $net
    [$b findITerm "A"] connect $net
    set prev [$b findITerm "Z"]
  }
  set net [odb::dbNet_create $block "s1l_$c"]
  $prev connect $net
  [$r2 findITerm "D"] connect $net

  set net [odb::dbNet_create $block "s2_$c"]
  [$r2 findITerm "Q"] connect $net
  [$r3 findITerm "D"] connect $net
}

set macro [odb::dbInst_create $block [$db findMaster "array_tile"] "macro0"]
place_inst $macro 40 54 $dbu
[$macro findITerm "clk"] connect $c2

ord::design_created

initialize_floorplan -die_area { 0 0 200 132 } -core_area { 0 0 200 132 } -site $site
source $tracks_file
source Nangate45/Nangate45.rc

create_clock -name c1 -period 0.30 [get_pins ha/CO]
create_clock -name c2 -period 0.30 [get_pins ha/S]
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk
estimate_parasitics -placement

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3 \
  -sink_clustering_size 8 -sink_clustering_max_diameter 60
clock_tree_synthesis -sink_clustering_enable -useful_skew
set_propagated_clock [all_clocks]
estimate_parasitics -placement

set c2_bufs [get_cells -quiet delaybuf_*_c2*]
set heads {}
set sinks {}
foreach inst $c2_bufs {
  set name [get_full_name $inst]
  set in_net [get_full_name [get_nets -of_objects [get_pins $name/A]]]
  if { ![string match delaynet_* $in_net] } {
    lappend heads $in_net
  }
  set out_net [get_nets -of_objects [get_pins $name/Z]]
  foreach pin [get_pins -quiet -of_objects $out_net -filter "direction==input"] {
    if { [get_property $pin lib_pin_name] eq "CK" } {
      lappend sinks [get_full_name $pin]
    }
  }
}
set heads [lsort -unique $heads]
set sinks [lsort -unique $sinks]

set heads_on_c2 1
foreach h $heads {
  if { [string match *c1* $h] } {
    set heads_on_c2 0
  }
}
set sinks_on_c2 1
foreach s $sinks {
  if { ![regexp {^r2_[4-7]/CK$} $s] } {
    set sinks_on_c2 0
  }
}

set arr_r1_4 [get_property [get_pins r1_4/CK] arrival_max_rise]
set arr_r2_4 [get_property [get_pins r2_4/CK] arrival_max_rise]

check "c2 useful skew inserts delay buffers" \
  { expr { [llength $c2_bufs] > 0 } } 1
check "c2 delay buffer chains start on c2 nets" \
  { expr { [llength $heads] > 0 && $heads_on_c2 } } 1
check "c2 delay buffer chains terminate on c2 registers" \
  { expr { [llength $sinks] > 0 && $sinks_on_c2 } } 1
check "c2 r2_4 receives positive arrival shift over r1_4" \
  { expr { $arr_r2_4 - $arr_r1_4 > 0.1 } } 1

exit_summary
