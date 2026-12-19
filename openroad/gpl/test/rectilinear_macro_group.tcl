# fixed L-shaped block in a cluster group, overlapping a placement region:
# both the top-level and the region placer must account for its OVERLAP rects
source helpers.tcl
read_lef ./nangate45.lef
read_lef ./rectilinear_macro.lef
read_def ./rectilinear_macro.def

set block [ord::get_db_block]

set cluster [odb::dbGroup_create $block "cluster"]
$cluster addInst [$block findInst "block0"]

set region [odb::dbRegion_create $block "region"]
odb::dbBox_create $region 20000 20000 60000 60000
set group [odb::dbGroup_create $region "region"]
set i 0
foreach inst [$block getInsts] {
  if { [$inst isFixed] } {
    continue
  }
  $group addInst $inst
  incr i
  if { $i == 50 } {
    break
  }
}

global_placement -skip_nesterov_place
