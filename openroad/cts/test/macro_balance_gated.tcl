# A clock net that drives only macros, below a gate or buffer, is a macro
# tree: the latency balancer balances each macro on its own clock pin
# arrival plus its insertion delay, not the net's average. Twelve macros
# on gclk, half of them with a 150 ps insertion delay, the others 3.5 ps;
# registers stay on clk.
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

set block [ord::get_db_block]
set slow [[ord::get_db] findMaster array_tile_slow]
foreach i {1 3 5 7 9 11} {
  [$block findInst inst_$i] swapMaster $slow
}

# gbuf on clk drives all twelve macros, and nothing else, on gclk.
set db [ord::get_db]
set gbuf [odb::dbInst_create $block [$db findMaster BUF_X1] gbuf]
$gbuf setLocation 600000 600000
$gbuf setPlacementStatus PLACED
set gclk [odb::dbNet_create $block gclk]
$gclk setSigType CLOCK
[$gbuf findITerm A] connect [$block findNet clk]
[$gbuf findITerm Z] connect $gclk
for { set i 0 } { $i < 12 } { incr i } {
  set ck [[$block findInst inst_$i] findITerm clk]
  $ck disconnect
  $ck connect $gclk
}

source Nangate45/Nangate45.rc
source $layer_rc_file
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk

create_clock -name core -period 5 clk

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3

clock_tree_synthesis -sink_clustering_enable

set_propagated_clock [all_clocks]
estimate_parasitics -placement

# max_clock_tree_path of each macro, rise and fall averaged (ns).
set insertion_delay {array_tile 0.0035 array_tile_slow 0.150}

proc macro_internal_clock_spread { } {
  set internal {}
  foreach inst [$::block getInsts] {
    set master [[$inst getMaster] getName]
    if { ![dict exists $::insertion_delay $master] } {
      continue
    }
    set arrival \
      [get_property [get_pins [$inst getName]/clk] arrival_max_rise]
    lappend internal [expr { $arrival + [dict get $::insertion_delay $master] }]
  }
  return [expr {
    [tcl::mathfunc::max {*}$internal]
    - [tcl::mathfunc::min {*}$internal]
  }]
}

check "the macros clock their insides within 50 ps of each other" \
  { expr { [macro_internal_clock_spread] < 0.050 } } 1

exit_summary
