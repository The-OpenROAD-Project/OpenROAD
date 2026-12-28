# repair_timing -setup -pnr_aware with only the split move, on the
# starved-band design packed to 80%: the split buffer is sited for the wider
# cell it is resized to, so it ends wider and clear of its neighbors.
set pack_percent 80
source "pnr_aware_congestion_setup.tcl"

repair_timing -setup -sequence split -skip_last_gasp -skip_crit_vt_swap \
  -pnr_aware

report_after $before
report_split_buffers $before
