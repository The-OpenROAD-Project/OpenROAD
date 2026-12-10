# repair_timing -setup -pnr_aware with only the buffer move, on the
# starved-band design: each buffer is sited in the emptiest GCell near its
# planned location and must be on a row origin and the site grid.
source "pnr_aware_congestion_setup.tcl"

repair_timing -setup -sequence buffer -skip_last_gasp -skip_crit_vt_swap \
  -pnr_aware

report_after $before
