# Test if we error correctly when unfixed cells don't fit in the core area.
source "helpers.tcl"

read_lef "./Nangate45/Nangate45.lef"
read_lef "./testcases/macro_only.lef"

read_def "./testcases/unfixed_cells_dont_fit_in_core.def"

catch { check_macro_placement }
