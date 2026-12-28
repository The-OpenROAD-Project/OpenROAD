# repair_timing -setup -pnr_aware on the starved-band design. A rebuffering
# candidate with nowhere acceptable to go is dropped. Compare with
# repair_setup_pnr_aware_off.
source "pnr_aware_congestion_setup.tcl"

repair_timing -setup -pnr_aware

report_after $before
