# Compare GCD LP fill output against the reference DEF.
set fin_test_dir [file dirname [file normalize [info script]]]
source [file join $fin_test_dir helpers.tcl]
set test_name gcd_lp_min_fill

read_lef [file join $fin_test_dir sky130hd sky130hd.tlef]
read_lef [file join $fin_test_dir sky130hd sky130_fd_sc_hd_merged.lef]
read_def [file join $fin_test_dir gcd_prefill.def]

foreach option {-solver_threads -num_threads} {
  if {
    ![catch {
      lp_fill -rules [file join $fin_test_dir fill.json] \
        -objective min_fill -window_size 50 -resolution 4 $option 1
    } message]
    || [string first "STA-0562" $message] < 0
  } {
    error "Expected removed thread option $option to be rejected: $message"
  }
}

set_thread_count 4
lp_fill -rules [file join $fin_test_dir fill.json] \
  -objective min_fill -solver glop \
  -window_size 50 -resolution 4 \
  -min_density 0.10 -max_density 0.70 \
  -min_tile_density 0.10 -max_tile_density 0.70 \
  -area [ord::get_core_area]

set def_file [make_result_file $test_name.def]
write_def $def_file
if { [diff_files $def_file [file join $fin_test_dir $test_name.defok]] } {
  error "LP fill DEF differs from the reference result."
}
puts "pass"
