# A fixed std cell inside the macro placement area makes the macro placement
# infeasible.
source "helpers.tcl"

read_lef "./Nangate45/Nangate45.lef"
read_lef "./testcases/macro_only.lef"

read_def "./testcases/io_constraints1.def"

place_inst -cell BUF_X1 -name fixed_buf -orient R0 -status FIRM -loc "20 20"
catch { check_macro_placement }
