# clock_tree_synthesis -buffering model selects H-tree buffering from the load
# each level drives, choosing among several clock buffer sizes.
source "helpers.tcl"
source "cts-helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef

make_array 600 600000 600000
ord::design_created

create_clock -period 5 clk

set_wire_rc -clock -layer metal5
set_wire_rc -signal -layer metal3

catch {
  clock_tree_synthesis -buffering foo
} error
puts $error

clock_tree_synthesis -buffering model \
  -sink_clustering_enable \
  -sink_clustering_buffer CLKBUF_X1 \
  -root_buf CLKBUF_X3 \
  -buf_list {CLKBUF_X1 CLKBUF_X2 CLKBUF_X3}

# The delay model's scratch block is removed after CTS.
puts "child blocks: [llength [[ord::get_db_block] getChildren]]"

report_cts

report_clock_latency
