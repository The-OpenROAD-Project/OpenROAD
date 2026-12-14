# Reports the margins around a worker's route box that are derived from the
# rules of each layer.
source "helpers.tcl"
read_lef Nangate45/Nangate45_tech.lef
read_def layer_safe_dist.def
set_debug_level DRT safe_dist 1
drt::check_drc -output_file [make_result_file layer_safe_dist.drc]
