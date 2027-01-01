# A dont_touch register behind a clock gate must not be disconnected when
# LatencyBalancer applies useful skew, while its movable siblings are still
# buffered.
source "helpers.tcl"
source Nangate45/Nangate45.vars
read_liberty $liberty_file
read_lef Nangate45/Nangate45.lef
read_def useful_skew_clock_gate.def

# Put r3_0 on gclk so gclk has mixed useful-skew targets across its sinks.
set block [ord::get_db_block]
set gclk [$block findNet gclk]
set r3_0_ck [[$block findInst r3_0] findITerm CK]
$r3_0_ck disconnect
$r3_0_ck connect $gclk

source Nangate45/Nangate45.rc
create_clock -name clk -period 0.30 clk
set_wire_rc -signal -layer $wire_rc_layer
set_wire_rc -clock -layer $wire_rc_layer_clk
estimate_parasitics -placement

set_dont_touch [get_cells r2_0]
set_cts_config -root_buf CLKBUF_X3 \
  -buf_list CLKBUF_X3 \
  -sink_clustering_size 9 \
  -sink_clustering_max_diameter 60

set failed [catch {
  tee -quiet -variable log {
    clock_tree_synthesis -sink_clustering_enable -useful_skew
  }
} message]
if { $failed } {
  puts $log
  puts $message
}

set r2_0_ck [[$block findInst r2_0] findITerm CK]
set r2_1_ck [[$block findInst r2_1] findITerm CK]

check "CTS with useful skew completes" { set failed } 0
check "odb did not refuse a dont_touch disconnect" \
  { string match {*ODB-0370*} $log } 0
check "dont_touch register stays on gclk" { [$r2_0_ck getNet] getName } gclk
check "movable sibling r2_1 was buffered off gclk" \
  { expr { [[$r2_1_ck getNet] getName] ne "gclk" } } 1
check "useful skew inserted delay buffers" \
  { expr { [llength [get_cells -quiet delaybuf_*]] > 0 } } 1

exit_summary
