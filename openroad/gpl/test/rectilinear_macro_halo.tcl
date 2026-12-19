# fixed cell inside the halo of a fixed L-shaped block that comes after it in
# the instance list: the halo must not turn the cell's sites into dummies
source helpers.tcl
read_lef ./nangate45.lef
read_lef ./rectilinear_macro.lef
read_def ./rectilinear_macro.def

set block [ord::get_db_block]

# Recreate the block so that it is the last instance; create before
# destroying so the new one does not reuse the old one's slot.
set old [$block findInst "block0"]
set macro [odb::dbInst_create $block [$old getMaster] "block1"]
odb::dbInst_destroy $old
$macro setLocation 20000 20000
$macro setPlacementStatus FIRM
$macro setHalo 2000 2000 2000 2000 0

# In the notch, within the halo right of the vertical leg.
set cell [$block findInst "_000_"]
$cell setLocation 31400 34000
$cell setOrient R0
$cell setPlacementStatus FIRM

global_placement -skip_nesterov_place
