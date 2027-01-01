# scan_opt in a design with hierarchy.  The links that it moves get ports on
# the modules that they cross, and the hierarchy rules of check_axioms hold.
source "helpers.tcl"
source "scan_opt_helpers.tcl"

read_lef sky130hd/sky130hd.tlef
read_lef sky130hd/sky130_fd_sc_hd_merged.lef
read_liberty sky130hd/sky130_fd_sc_hd__tt_025C_1v80.lib

read_verilog scan_stitch_hier_sky130.v
link_design scan_hier -hier

create_clock -name main_clock -period 2.0000 -waveform {0.0000 1.0000} [get_ports {clock}]

scan_replace
scatter_insts 0
execute_dft_plan

set lasts [scan_chain_last_cells]
scatter_insts 11
scan_opt

check_scan_chains $lasts
check_axioms

set verilog_file [make_result_file scan_opt_hier_sky130.v]
write_verilog $verilog_file
diff_files $verilog_file scan_opt_hier_sky130.vok
