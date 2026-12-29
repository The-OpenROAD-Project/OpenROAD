# Pin a can only sit on the single M3 track of a pattern without a step, and
# mirroring the block about the Y axis then leaves the M5 pin b off its tracks,
# so the abstract allows only MX.
source "helpers.tcl"

read_lef "asap7/asap7_tech_1x_201209.lef"
read_def "abstract_lef_symmetry_single_track.def"

set lef_file [make_result_file abstract_lef_symmetry_single_track.lef]
write_abstract_lef $lef_file

diff_files $lef_file "abstract_lef_symmetry_single_track.lefok"
