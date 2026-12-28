# repair_timing -setup -pnr_aware with only the clone move, on the
# starved-band design: each clone is sited like a rebuffered buffer and must
# be on a row origin and the site grid.
source "pnr_aware_congestion_setup.tcl"

repair_timing -setup -sequence clone -skip_last_gasp -skip_crit_vt_swap \
  -pnr_aware

report_after $before
