# The latency balancer leaves a clock net in -skip_nets alone when it
# descends through a macro tree. gbuf on clk drives registers at both ends
# of the die on gclk, which is skipped and dont_touch: padding them would
# change a net CTS was told to skip, and odb refuses to disconnect a pin
# of a dont_touch net (ODB-0372).
source "helpers.tcl"

source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_liberty array_tile_ins_delay.lib
read_liberty array_tile_slow.lib
read_lef Nangate45/Nangate45.lef
read_lef array_tile_ins_delay.lef
read_lef array_tile_slow.lef
read_lef macro_skew_big.lef
read_def macro_skew.def

set db [ord::get_db]
set block [ord::get_db_block]
set slow [$db findMaster array_tile_slow]
foreach i {1 3 5 7 9 11} {
  [$block findInst inst_$i] swapMaster $slow
}

set clk_net [$block findNet clk]
set gbuf [odb::dbInst_create $block [$db findMaster BUF_X1] gbuf]
$gbuf setLocation 144000 140000
$gbuf setPlacementStatus PLACED
set gclk [odb::dbNet_create $block gclk]
$gclk setSigType CLOCK
[$gbuf findITerm A] connect $clk_net
[$gbuf findITerm Z] connect $gclk
foreach i {0 11} {
  foreach j {0 1 2 3 4 5 6 7} {
    set ck [[$block findInst ff_${i}_$j] findITerm CK]
    $ck disconnect
    $ck connect $gclk
  }
}

source Nangate45/Nangate45.rc
source $layer_rc_file
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk

create_clock -name core -period 5 clk
set_dont_touch [get_nets gclk]

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3 -skip_nets gclk

set failed [catch { tee -quiet -variable log { clock_tree_synthesis } } message]
if { $failed } {
  puts $log
  puts $message
}
check "CTS completes" { set failed } 0
check "the skipped net keeps its driver and sixteen registers" \
  { llength [$gclk getITerms] } 17
check "gbuf still drives the skipped net" \
  { [[$gbuf findITerm Z] getNet] getName } gclk

exit_summary
