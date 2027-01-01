# A cts_latency_offset that CTS does not apply stops clock_tree_synthesis:
# with -no_insertion_delay the latency balancer does not run.
source "helpers.tcl"

source Nangate45/Nangate45.vars
read_liberty Nangate45/Nangate45_typ.lib
read_liberty array_tile_ins_delay.lib
read_lef Nangate45/Nangate45.lef
read_lef array_tile_ins_delay.lef
read_def insertion_delay.def

source Nangate45/Nangate45.rc
source $layer_rc_file
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk

create_clock -name core -period 5 clk

set_cts_config -wire_unit 20 \
  -distance_between_buffers 100 \
  -sink_clustering_size 10 \
  -sink_clustering_max_diameter 60 \
  -num_static_layers 1 \
  -root_buf CLKBUF_X3 \
  -buf_list CLKBUF_X3

set_cts_latency_offset -offset 0.05 inst_0
catch { clock_tree_synthesis -sink_clustering_enable -no_insertion_delay } err
puts $err
