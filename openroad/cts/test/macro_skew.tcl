# Macros are clustered within the macro clustering diameter, 50 um by
# default, whatever the size of the largest macro. Twelve small macros
# 150 um apart, each beside registers of its own, and one 120 um block
# with no clock: no clock net may drive two of the small macros.
source "helpers.tcl"

source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_liberty array_tile_ins_delay.lib
read_lef Nangate45/Nangate45.lef
read_lef array_tile_ins_delay.lef
read_lef macro_skew_big.lef
read_def macro_skew.def

source Nangate45/Nangate45.rc
source $layer_rc_file
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk

create_clock -name core -period 5 clk

set_cts_config -root_buf CLKBUF_X3 -buf_list CLKBUF_X3

clock_tree_synthesis -sink_clustering_enable

proc shared_macro_nets { } {
  set shared 0
  foreach inst [[ord::get_db_block] getInsts] {
    if { [[$inst getMaster] getName] ne "array_tile" } {
      continue
    }
    set macros 0
    foreach iterm [[[$inst findITerm clk] getNet] getITerms] {
      if { [[[$iterm getInst] getMaster] isBlock] } {
        incr macros
      }
    }
    if { $macros > 1 } {
      incr shared
    }
  }
  return $shared
}

check "the macro clustering diameter is the default" \
  { cts::get_macro_clustering_max_diameter } 50
check "no clock net drives two macros" { shared_macro_nets } 0

exit_summary
