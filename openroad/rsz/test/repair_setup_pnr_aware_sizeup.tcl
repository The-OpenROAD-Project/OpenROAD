# repair_timing -setup -pnr_aware with only the sizeup move, on the
# starved-band design: an upsize is refused when the instance's GCell is over
# its congestion ceiling or the GCells around it have no room, and an upsized
# instance never moves.
source "pnr_aware_congestion_setup.tcl"

set masters [snapshot_masters]
repair_timing -setup -sequence sizeup -skip_last_gasp -skip_crit_vt_swap \
  -pnr_aware

report_after $before
report_resizes $masters
