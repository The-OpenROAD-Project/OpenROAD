# clock_tree_synthesis -buffering model with only clock wire RC set: buffer
# wire lengths are left unconstrained.
source "helpers.tcl"
source "cts-helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef

make_array 300
ord::design_created

create_clock -period 5 clk

set_wire_rc -clock -layer metal5

clock_tree_synthesis -buffering model \
  -sink_clustering_enable \
  -sink_clustering_buffer CLKBUF_X1 \
  -root_buf CLKBUF_X3 \
  -buf_list {CLKBUF_X1 CLKBUF_X2 CLKBUF_X3}

report_cts

report_clock_latency
