# Verify that -congestion_only applies to that global_route only: a later
# global route that does not ask for it routes in full and writes guides.
source "helpers.tcl"
read_lef "Nangate45/Nangate45.lef"
read_def "gcd.def"

global_route -congestion_only -allow_congestion

global_route -allow_congestion

set guides 0
foreach net [[ord::get_db_block] getNets] {
  incr guides [llength [$net getGuides]]
}
check "A global route after -congestion_only writes guides" {
  expr { $guides > 0 }
} 1

exit_summary
