# Verify followpin generation on a multi-height multi-site floorplan combining:
# 1. A tall site (tall_site, 2.8um) with placed TALL_CELL instances (u0 in
#    ROW_0 N and u1 in ROW_1 FS) whose metal1 supply pins sit at an asymmetric
#    interior VDD rail (+1.70um, not the 1.40um midpoint — completely missed by
#    uniform-pitch row-edge rails), a top VSS rail on the shared row edge
#    (+2.80um), and a shifted bottom VSS rail (-0.06um center, straddling y=0
#    while overhanging the core boundary by 0.20um > width/2).
# 2. A fully covered taller companion row (quad_site, 5.6um) listed first in
#    DEF order, which must not inject duplicate or misplaced rails through
#    u0/u1.
# 3. A non-overlapping site with no site-height cell master (plain_site, 1.4um),
#    plus a 2x-height macro (DOUBLE_PLAIN_CELL, 2.8um) that still declares
#    SITE plain_site.  The height check must ignore DOUBLE_PLAIN_CELL so
#    ROW_PLAIN falls back to 1.4um row-edge rails rather than emitting a bogus
#    rail a full row above ROW_PLAIN.
# 4. A distinct same-height site (alt_tall_site, 2.8um) with a 2-rail master
#    (ALT_TALL_CELL, VSS at 0.0um and VDD at 2.8um).  The site check must ignore
#    ALT_TALL_CELL when scanning tall_site so tall_site keeps TALL_CELL's 3-rail
#    spec instead of picking the 2-rail ALT_TALL_CELL and losing the interior
#    VDD rail.
# 5. Both primary followpins on the pin layer (metal1, exact on cell pins) and
#    secondary followpins on a RIGHTWAYONGRIDONLY layer (metal3, snapped onto
#    routing tracks over the cell pins).
source "helpers.tcl"

read_lef Nangate45/Nangate45_tech.lef
read_lef core_grid_multiheight_site_followpins.lef
read_def core_grid_multiheight_site_followpins.def

set m3 [[ord::get_db_tech] findLayer metal3]
$m3 setRightWayOnGridOnly 1

set_voltage_domain -power VDD -ground VSS

define_pdn_grid -name "Core"
add_pdn_stripe -layer metal1 -width 0.28 -followpins
add_pdn_stripe -layer metal3 -width 0.28 -followpins
add_pdn_stripe -layer metal4 -width 0.48 -pitch 5.0 -offset 2.5
add_pdn_connect -layers {metal1 metal3} -split_cuts {metal2 5.0}
add_pdn_connect -layers {metal3 metal4}

pdngen

set def_file [make_result_file core_grid_multiheight_site_followpins.def]
write_def $def_file
diff_files core_grid_multiheight_site_followpins.defok $def_file
