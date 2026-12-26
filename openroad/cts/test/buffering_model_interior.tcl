# clock_tree_synthesis -buffering model on a die large enough that interior
# H-tree levels, not only the deepest one, need buffers.
source "helpers.tcl"
source "cts-helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef

make_array 256 4000000 4000000
ord::design_created

create_clock -period 5 clk

set_wire_rc -clock -layer metal5
set_wire_rc -signal -layer metal3

clock_tree_synthesis -buffering model \
  -sink_clustering_enable \
  -sink_clustering_buffer CLKBUF_X1 \
  -root_buf CLKBUF_X3 \
  -buf_list {CLKBUF_X1 CLKBUF_X2 CLKBUF_X3}

# Buffers on the interior levels 1 and 2.
set block [ord::get_db_block]
foreach inst [$block getInsts] {
  set name [$inst getName]
  if { [regexp {^clkbuf_[12]_} $name] } {
    lappend interior "$name [[$inst getMaster] getName] [$inst getLocation]"
  }
}
puts [join [lsort $interior] "\n"]

report_cts

report_check_types -max_slew -max_capacitance
