# A clock net listed in -skip_nets must remain unmodified when LatencyBalancer
# applies useful skew, while non-skipped nets are still balanced.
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

proc net_pins { net } {
  set pins {}
  foreach iterm [$net getITerms] {
    lappend pins [$iterm getName]
  }
  return [lsort $pins]
}

set gclk_before [net_pins $gclk]
set_cts_config -root_buf CLKBUF_X3 \
  -buf_list CLKBUF_X3 \
  -sink_clustering_size 9 \
  -sink_clustering_max_diameter 60 \
  -skip_nets gclk

set failed [catch {
  tee -quiet -variable log {
    clock_tree_synthesis -sink_clustering_enable -useful_skew
  }
} message]
if { $failed } {
  puts $log
  puts $message
}

check "CTS with useful skew and -skip_nets completes" { set failed } 0
check "skipped net gclk pins are unchanged" { net_pins $gclk } $gclk_before
check "useful skew inserted delay buffers on non-skipped nets" \
  { expr { [llength [get_cells -quiet delaybuf_*]] > 0 } } 1

exit_summary
