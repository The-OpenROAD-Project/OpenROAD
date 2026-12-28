# repair_timing -setup -pnr_aware under PARALLEL_EVAL with only the split move,
# on the starved-band design packed solid: no GCell has room for a split
# buffer, so the move is screened out before it is generated and apply() never
# has to decline it.
set pack_percent 100
source "pnr_aware_congestion_setup.tcl"

set_thread_count 4
repair_timing -setup -phases PARALLEL_EVAL -sequence split -pnr_aware

report_after $before
report_split_buffers $before
