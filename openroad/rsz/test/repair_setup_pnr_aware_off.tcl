# repair_timing -setup without -pnr_aware on the starved-band design: the
# control for repair_setup_pnr_aware_congestion.
source "pnr_aware_congestion_setup.tcl"

repair_timing -setup

report_after $before
