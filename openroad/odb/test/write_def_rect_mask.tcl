source "helpers.tcl"

read_lef "data/sky130hd/sky130hd_multi_patterned.tlef"
read_def "data/rect_mask.def"

set out_def [make_result_file "write_def_rect_mask.def"]
write_def $out_def

diff_files $out_def "write_def_rect_mask.defok"

# Verify read_def parses the written DEF into a fresh chip without error
odb::dbChip_destroy [[ord::get_db] getChip]
read_def $out_def

puts "pass"
exit 0
