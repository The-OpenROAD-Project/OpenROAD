# Verify followpin generation on a multi-height multi-site floorplan combining:
# 1. A tall site (tall_site, 2.8um) whose standard cell defines an asymmetric
#    interior VDD rail (+1.6um), a shifted bottom VSS pin (-0.14um center,
#    overhanging the row/core boundary by 0.225um > width/2), and a flipped
#    companion row (ROW_1, FS).
# 2. A fully covered taller companion row (quad_site, 5.6um) listed first in
#    DEF order, which must not duplicate or displace the tall_site rails.
# 3. A non-overlapping site with no cell master (plain_site, 1.4um), which must
#    still receive unsnapped rails on its row edges.
# 4. Secondary followpin rails on a RIGHTWAYONGRIDONLY layer (metal3) whose
#    cross-layer pin offsets snap onto routing tracks.
source "helpers.tcl"

read_lef Nangate45/Nangate45_tech.lef
read_lef core_grid_multiheight_site_followpins.lef
read_def core_grid_multiheight_site_followpins.in.def

set m3 [[ord::get_db_tech] findLayer metal3]
$m3 setRightWayOnGridOnly 1
make_tracks metal3 -y_offset 0.02 -y_pitch 0.20

add_global_connection -net VDD -pin_pattern {^VDD$} -power
add_global_connection -net VSS -pin_pattern {^VSS$} -ground

set_voltage_domain -power VDD -ground VSS

define_pdn_grid -name "Core"
add_pdn_stripe -layer metal3 -width 0.28 -followpins
add_pdn_stripe -layer metal4 -width 0.48 -pitch 5.0 -offset 2.5
add_pdn_connect -layers {metal3 metal4}

pdngen

set def_file [make_result_file core_grid_multiheight_site_followpins.def]
write_def $def_file
diff_files core_grid_multiheight_site_followpins.defok $def_file
