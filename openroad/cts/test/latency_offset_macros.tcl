# set_cts_latency_offset on a clock that drives only macros: CTS builds
# a single tree with no sub-trees, which the latency balancer has nothing
# to balance against, yet the offset still applies. The macro asked for
# 50 ps late sits behind a clock buffer, so the balancer reaches it
# through the buffer. The result is printed as a boolean so the golden
# survives STA changes.
source "helpers.tcl"

source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_liberty array_tile_ins_delay.lib
read_lef Nangate45/Nangate45.lef
read_lef array_tile_ins_delay.lef
read_def insertion_delay.def

# Leave only macros on clk: the registers are taken off it, three more
# macros are added, inst_3 behind a buffer.
set db [ord::get_db]
set block [ord::get_db_block]
set clk [$block findNet clk]
foreach iterm [$clk getITerms] {
  if { ![[$iterm getInst] isBlock] } {
    $iterm disconnect
  }
}
set tile [$db findMaster array_tile]
foreach {name x y} {inst_1 180000 50400 inst_2 5700 180000 inst_3 180000 180000} {
  set inst [odb::dbInst_create $block $tile $name]
  $inst setLocation $x $y
  $inst setPlacementStatus FIRM
}
foreach name {inst_1 inst_2} {
  [[$block findInst $name] findITerm clk] connect $clk
}
set buf [odb::dbInst_create $block [$db findMaster BUF_X1] buf_3]
$buf setLocation 170000 170000
$buf setPlacementStatus PLACED
[$buf findITerm A] connect $clk
set clk_3 [odb::dbNet_create $block clk_3]
[$buf findITerm Z] connect $clk_3
[[$block findInst inst_3] findITerm clk] connect $clk_3

source Nangate45/Nangate45.rc
source $layer_rc_file
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk

create_clock -name core -period 5 clk

set_cts_config -wire_unit 20 \
  -distance_between_buffers 100 \
  -num_static_layers 1 \
  -root_buf CLKBUF_X3 \
  -buf_list CLKBUF_X3

set offset 0.05
set_cts_latency_offset -offset $offset inst_3
clock_tree_synthesis

set_propagated_clock [all_clocks]
estimate_parasitics -placement

proc arrival { inst } {
  return [get_property [get_pins $inst/clk] arrival_max_rise]
}
set others [expr { ([arrival inst_0] + [arrival inst_1] + [arrival inst_2]) / 3 }]
set skew [expr { [arrival inst_3] - $others }]
puts "Macro clocked the offset after the other macros within 0.015 ns:\
  [expr { abs($skew - $offset) < 0.015 }]"
