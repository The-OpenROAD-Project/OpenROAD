# The latency balancer stops at a pin an SDC clock is defined on when it
# descends through a macro tree. gbuf on clk drives registers at both ends
# of the die on gclk, the source of clock gen: gen is balanced as its own
# tree, and its registers have no arrival from clk to balance against
# (CTS-179).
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
create_clock -name gen -period 5 [get_pins gbuf/Z]

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3

set failed [catch { tee -quiet -variable log { clock_tree_synthesis } } message]
if { $failed } {
  puts $log
  puts $message
}
check "CTS completes" { set failed } 0
check "no clk arrival is looked for at gen's registers" \
  { string match {*CTS-0179*} $log } 0
set gbuf_driver [[[[$gbuf findITerm A] getNet] getFirstOutput] getInst]
check "gbuf is not padded" \
  { string match delaybuf_* [$gbuf_driver getName] } 0

exit_summary
