set fin_test_dir [file dirname [file normalize [info script]]]
source [file join $fin_test_dir helpers.tcl]
read_lef [file join $fin_test_dir sky130hd sky130hd.tlef]
read_lef [file join $fin_test_dir sky130hd sky130_fd_sc_hd_merged.lef]
read_def [file join $fin_test_dir gcd_prefill.def]

set fills_before [llength [[ord::get_db_block] getFills]]
tee -variable check_log [list continuous_density_check \
  -window_size 50 -layers {met2 met3}]
if { [llength [[ord::get_db_block] getFills]] != $fills_before } {
  error "Continuous density checking must not change fills."
}
foreach layer {met2 met3} {
  set expected "Continuous density: layer=$layer, min="
  if { [string first $expected $check_log] < 0 } {
    error "Missing density summary: $expected"
  }
}
foreach unexpected {below_minimum above_maximum evaluated_event_windows bounds_um} {
  if { [string first $unexpected $check_log] >= 0 } {
    error "Unexpected output: $unexpected"
  }
}
foreach {args expected} {
  {} FIN-0032
  {-window_size 50 -area {10 10 200}} FIN-0038
  {-window_size 50 -layers unknown_layer} FIN-0027
  {-window_size 0} FIN-0038
  {-window_size 500} FIN-0024
  {-window_size 4 -report unused.json} STA-0562
  {-window_size 4 -min_density 0.2} STA-0562
  {-window_size 4 -max_density 0.7} STA-0562
} {
  if {
    ![catch { continuous_density_check {*}$args } message]
    || [string first $expected $message] < 0
  } {
    error "Expected '$expected'; got '$message'."
  }
}
continuous_density_check -window_size 50
set die_area [ord::get_die_area]
continuous_density_check -window_size 50 -layers {met2} -area $die_area
puts "pass"
