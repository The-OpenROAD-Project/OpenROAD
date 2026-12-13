# write_abstract_lef -bloat_factor 0 writes the obstructions as they are:
# the shapes of each layer merged, without bloating them.
source "helpers.tcl"

read_lef "Nangate45/Nangate45.lef"
read_lef "Nangate45/Nangate45_stdcell.lef"
read_def "data/gcd/gcd_pdn.def"

set lef_file [make_result_file abstract_lef_detailed.lef]

write_abstract_lef -bloat_factor 0 $lef_file

diff_files $lef_file "abstract_lef_detailed.lefok"
