# A cell whose site has no rows cannot be placed: detailed_placement and
# improve_placement both stop with an error naming the problem.
source "helpers.tcl"
read_lef Nangate45/Nangate45.lef
read_lef site_without_rows.lef
read_def site_without_rows.def

check_error "detailed_placement leaves the cell illegal" {
  detailed_placement
} DPL-0701

check_error "improve_placement names the cell off its site's rows" {
  improve_placement
} DPL-0406
exit_summary
