# repair_timing -setup -pnr_aware with only the split move, on the
# starved-band design: each split buffer is sited like a rebuffered one and
# must be on a row origin and the site grid.
source "pnr_aware_congestion_setup.tcl"

repair_timing -setup -sequence split -skip_last_gasp -skip_crit_vt_swap \
  -pnr_aware

report_after $before
