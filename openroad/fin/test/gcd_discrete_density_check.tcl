# Compare GCD density metrics before and after LP fill with reference results.
set fin_test_dir [file dirname [file normalize [info script]]]
source [file join $fin_test_dir helpers.tcl]
set test_name gcd_discrete_density_check

read_lef [file join $fin_test_dir sky130hd sky130hd.tlef]
read_lef [file join $fin_test_dir sky130hd sky130_fd_sc_hd_merged.lef]

set result_file [make_result_file $test_name.rpt]
set stream [open $result_file w]
foreach {phase def_name expected_fills} {
  before_fill gcd_prefill.def 0
  after_fill gcd_lp_min_fill.defok 9673
} {
  if { $phase eq "after_fill" } {
    odb::dbChip_destroy [odb::dbDatabase_getChip [ord::get_db]]
  }
  read_def [file join $fin_test_dir $def_name]
  set fills_before [llength [[ord::get_db_block] getFills]]
  if { $fills_before != $expected_fills } {
    error "Unexpected fill count for $phase: $fills_before."
  }
  tee -variable check_log [list discrete_density_check -window_size 50 -resolution 4 \
    -layers {met1 met2 met3 met4 met5} -num_threads 1 \
    -min_density 0.10 -max_density 0.70]
  if { [llength [[ord::get_db_block] getFills]] != $fills_before } {
    error "Density checking must not change fills."
  }
  puts $stream $phase
  puts -nonewline $stream $check_log
}
close $stream
if { [diff_files $result_file [file join $fin_test_dir $test_name.ok]] } {
  error "Density metrics differ from the reference results."
}
puts "pass"
