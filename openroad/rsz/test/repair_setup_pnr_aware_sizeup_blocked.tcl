# repair_timing -setup -pnr_aware with only the sizeup move, under a hard
# blockage over the whole core: no GCell has usable room, so no upsize that
# grows a cell is accepted.
source "pnr_aware_congestion_setup.tcl"

set block [ord::get_db_block]
set core [$block getCoreArea]
odb::dbBlockage_create $block [$core xMin] [$core yMin] [$core xMax] \
  [$core yMax]

set masters [snapshot_masters]
repair_timing -setup -sequence sizeup -skip_last_gasp -skip_crit_vt_swap \
  -pnr_aware

report_after $before
report_resizes $masters
