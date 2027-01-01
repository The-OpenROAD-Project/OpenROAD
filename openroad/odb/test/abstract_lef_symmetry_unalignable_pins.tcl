# Mirroring the block about the Y axis leaves its M3 and M5 pins with no
# location that puts both on the track-grid, so its abstract allows only MX.
source "helpers.tcl"

read_lef "asap7/asap7_tech_1x_201209.lef"
read_def "abstract_lef_symmetry_unalignable_pins.def"

set lef_file [make_result_file abstract_lef_symmetry_unalignable_pins.lef]
write_abstract_lef $lef_file

diff_files $lef_file "abstract_lef_symmetry_unalignable_pins.lefok"
