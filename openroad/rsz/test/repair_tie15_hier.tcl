# repair_tie_fanout where the tie cell is inside a module and its net leaves
# the module through three ports, two of them to ports of the design.  Each
# port of the design gets a tie cell in the top module.  The hierarchical
# nets that led from the old tie cell to those ports have to go with it.
source "helpers.tcl"
source "resizer_helpers.tcl"

set test_name repair_tie15_hier

read_liberty asap7/asap7sc7p5t_INVBUF_RVT_FF_nldm_220122.lib.gz
read_liberty asap7/asap7sc7p5t_SIMPLE_RVT_FF_nldm_211120.lib.gz
read_lef asap7/asap7_tech_1x_201209.lef
read_lef asap7/asap7sc7p5t_28_R_1x_220121a.lef

read_verilog $test_name.v
link_design -hier top

# This leaves one net inside LEAF that joins the tie cell to all three
# outputs of the module.
remove_buffers mid/leaf/buf0 mid/leaf/buf1 mid/leaf/buf2
check_axioms

repair_tie_fanout TIEHIx1_ASAP7_75t_R/H
check_axioms
check_ties TIEHIx1_ASAP7_75t_R

set verilog_file [make_result_file $test_name.v]
write_verilog $verilog_file
diff_files $verilog_file $test_name.vok
