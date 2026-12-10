# repair_timing -setup -pnr_aware under PARALLEL_EVAL with several moves and
# worker threads, on the starved-band design: added cells must be on a row
# origin and the site grid, and an upsized instance never moves.
source "pnr_aware_congestion_setup.tcl"

set masters [snapshot_masters]
set_thread_count 4
repair_timing -setup -phases PARALLEL_EVAL -sequence "sizeup buffer split" \
  -pnr_aware

report_after $before
report_resizes $masters
