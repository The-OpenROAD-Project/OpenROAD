# A fenced partition after an unfenced one must match a fresh fenced run;
# properties left by the first run must not leak into the second.
source "helpers.tcl"
source flow_helpers.tcl

read_liberty "Nangate45/Nangate45_typ.lib"
read_lef Nangate45/Nangate45.lef
read_verilog gcd.v
link_design gcd

read_sdc gcd_nangate45.sdc

# Pins on the die edge fall outside the fence; the unplaced instances
# at the origin fall inside it.
initialize_floorplan -die_area "0 0 100 100" -core_area "10 10 90 90" \
  -site FreePDK45_38x28_10R_NP_162NW_34O
make_tracks
place_pins -hor_layers metal3 -ver_layers metal2

triton_part_design -solution_file [make_result_file partition_gcd_rerun_all.part]

set part_file [make_result_file partition_gcd_rerun.part]
triton_part_design -solution_file $part_file \
  -fence_flag true \
  -fence_lx -10 -fence_ly -10 -fence_ux 10 -fence_uy 10

# The fence bounds are appended to the solution file name
diff_files partition_gcd_rerun.partok "${part_file}.lx_-10.ly_-10.ux_10.uy_10"
