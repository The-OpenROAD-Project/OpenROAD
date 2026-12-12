# Compare GCD density metrics before and after LP fill with reference results.
cd [file dirname [file normalize [info script]]]

set_thread_count 1
read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130_fd_sc_hd_merged.lef

foreach {phase def_name expected_fills} {
  before_fill gcd_prefill.def 0
  after_fill gcd_lp_min_fill.defok 11732
} {
  puts $phase
  if { $phase eq "after_fill" } {
    odb::dbChip_destroy [odb::dbDatabase_getChip [ord::get_db]]
  }
  read_def $def_name
  set fills_before [llength [[ord::get_db_block] getFills]]
  if { $fills_before != $expected_fills } {
    error "Unexpected fill count for $phase: $fills_before."
  }
  discrete_density_check -window_size 50 -resolution 4 \
    -layers {met1 met2 met3 met4 met5} \
    -min_density 0.10 -max_density 0.70
  if { [llength [[ord::get_db_block] getFills]] != $fills_before } {
    error "Density checking must not change fills."
  }
}
