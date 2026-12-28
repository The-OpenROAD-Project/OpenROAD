# repair_timing -setup -pnr_aware under PARALLEL_EVAL with worker threads, on
# cells with hard halos: an edit to one makes the placement density grid stale,
# and the main thread must rebuild it before the next batch of worker plans.
source "pnr_aware_congestion_setup.tcl"

foreach inst [[ord::get_db_block] getInsts] {
  if { [[$inst getMaster] isCore] } {
    $inst setHalo 0 0 0 0 0
  }
}

set_thread_count 4
repair_timing -setup -phases PARALLEL_EVAL -sequence "unbuffer buffer" \
  -pnr_aware

report_after $before
