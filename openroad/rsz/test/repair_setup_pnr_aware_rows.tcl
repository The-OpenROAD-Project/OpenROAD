# repair_timing -pnr_aware reads the rows again after they change on the same
# block: with the rows moved off the cells' grid, the design no longer counts
# as legalized and the flag is ignored.
source "pnr_aware_congestion_setup.tcl"

set_debug_level RSZ pnr_aware 0

repair_timing -setup -pnr_aware

set block [ord::get_db_block]
set rows {}
foreach row [$block getRows] {
  lappend rows [list [$row getName] [$row getSite] [lindex [$row getOrigin] 0] \
      [lindex [$row getOrigin] 1] [$row getOrient] [$row getDirection] \
      [$row getSiteCount] [$row getSpacing]]
}
foreach row [$block getRows] {
  odb::dbRow_destroy $row
}
foreach row $rows {
  lassign $row name site x y orient direction count spacing
  odb::dbRow_create $block $name $site [expr { $x + 1 }] $y $orient $direction \
    $count $spacing
}

repair_timing -setup -pnr_aware
