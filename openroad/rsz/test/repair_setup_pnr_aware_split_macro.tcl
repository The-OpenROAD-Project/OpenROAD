# repair_timing -setup -pnr_aware with a split buffer sited below a macro's
# corner: dpl pushes the wider cell it is resized to off the macro.
set pack_percent 92
source "pnr_aware_congestion_setup.tcl"

read_lef repair_setup_pnr_aware_split_macro.lef
set block [ord::get_db_block]
set macro [[ord::get_db] findMaster SLIM_BLOCK]
# The first closes the 92% test's split site, the second touches the next.
foreach {name x y} {ram1 39.33 54.6 ram2 33.82 57.4} {
  set inst [odb::dbInst_create $block $macro $name]
  $inst setLocation [ord::microns_to_dbu $x] [ord::microns_to_dbu $y]
  $inst setPlacementStatus FIRM
}
# A hole that fits the inserted cell but not the one it is resized to.
foreach tap {pack_32_122 pack_32_123 pack_32_124
             pack_33_112 pack_33_114 pack_33_116 pack_33_118} {
  odb::dbInst_destroy [$block findInst $tap]
}

repair_timing -setup -sequence split -skip_last_gasp -skip_crit_vt_swap \
  -pnr_aware

report_after $before
report_split_buffers $before
