# Mirrored about the Y axis, the center of the odd-width pin a rounds down to
# 19 DBU from pin b's, off the 20 DBU track pitch, so the abstract allows only
# MX.
source "helpers.tcl"

read_lef "asap7/asap7_tech_1x_201209.lef"
read_def "abstract_lef_symmetry_odd_center.def"

set lef_file [make_result_file abstract_lef_symmetry_odd_center.lef]
write_abstract_lef $lef_file

diff_files $lef_file "abstract_lef_symmetry_odd_center.lefok"
