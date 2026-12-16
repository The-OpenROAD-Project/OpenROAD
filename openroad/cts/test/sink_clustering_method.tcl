# -sink_clustering_method of set_cts_config, reset_cts_config, and
# clock_tree_synthesis selects how sinks are clustered.
source "helpers.tcl"
source "cts-helpers.tcl"

read_liberty Nangate45/Nangate45_typ.lib
read_lef Nangate45/Nangate45.lef

make_array 300
sta::db_network_defined
create_clock -period 5 clk
set_wire_rc -clock -layer metal5

check "default" { cts::get_sink_clustering_method } curve
set_cts_config -sink_clustering_method cover
check "set_cts_config" { cts::get_sink_clustering_method } cover
reset_cts_config -sink_clustering_method
check "reset_cts_config" { cts::get_sink_clustering_method } curve
check_error "unknown method" \
  { set_cts_config -sink_clustering_method unknown } CTS-0234

tee -quiet -variable log {
  clock_tree_synthesis -root_buf CLKBUF_X3 \
    -buf_list CLKBUF_X3 \
    -sink_clustering_enable \
    -sink_clustering_size 10 \
    -sink_clustering_method cover
}
check "clock_tree_synthesis" { cts::get_sink_clustering_method } cover
check "clusters of 10 sinks" \
  { regexp {Total number of sinks after clustering: 30\.} $log } 1

exit_summary
