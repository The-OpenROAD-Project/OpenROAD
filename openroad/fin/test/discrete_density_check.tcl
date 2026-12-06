set fin_test_dir [file dirname [file normalize [info script]]]
source [file join $fin_test_dir helpers.tcl]

read_lef [file join $fin_test_dir sky130hd sky130hd.tlef]
read_lef [file join $fin_test_dir sky130hd sky130_fd_sc_hd_merged.lef]
read_def [file join $fin_test_dir gcd_prefill.def]

set fills_before [llength [[ord::get_db_block] getFills]]
set_thread_count 2
tee -variable check_log [list discrete_density_check \
  -window_size 50 -resolution 4 -layers {met2 met3 met2} \
  -min_density 0.10 -max_density 0.70]
if { [llength [[ord::get_db_block] getFills]] != $fills_before } {
  error "Density checking must not change fills."
}
foreach layer {met2 met3} {
  set expected "Discrete density: layer=$layer, min="
  if { [string first $expected $check_log] < 0 } {
    error "Missing density summary: $expected"
  }
}
if { [string first "layer=met1," $check_log] >= 0 } {
  error "Unexpected layer in selected-layer output."
}
if { [regexp -all {layer=met2,} $check_log] != 1 } {
  error "Duplicate layer must only be checked once."
}
foreach {args expected} {
  {-window_size 50} FIN-0025
  {-window_size 50 -resolution 4 -report unused.json} STA-0562
  {-window_size 50 -resolution 4 -layers unknown_layer} FIN-0027
  {-window_size 50 -resolution 4 -area {10 10 200}} FIN-0037
  {-window_size 50 -resolution 4 -num_threads 0} STA-0562
  {-window_size 50 -resolution 4 -min_density 0.8 -max_density 0.2} FIN-0037
  {-window_size 0 -resolution 4} FIN-0037
  {-window_size 50 -resolution 0} FIN-0037
  {-window_size 500 -resolution 4} FIN-0024
} {
  if {
    ![catch { discrete_density_check {*}$args } message]
    || [string first $expected $message] < 0
  } {
    error "Expected '$expected'; got '$message'."
  }
}
foreach threads {1 4} {
  set_thread_count $threads
  tee -variable threaded_log [list discrete_density_check \
    -window_size 50 -resolution 4 -layers {met2 met3} \
    -min_density 0.10 -max_density 0.70]
  if { $threaded_log ne $check_log } {
    error "Density metrics changed with the global thread count."
  }
}
discrete_density_check -window_size 50 -resolution 4
set die_area [ord::get_die_area]
discrete_density_check -window_size 50 -resolution 4 -layers {met2} -area $die_area
puts "pass"
