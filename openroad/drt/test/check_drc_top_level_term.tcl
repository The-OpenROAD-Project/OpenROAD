# check_drc twice on a routed design whose clk term is above the top
# routing layer. When detailed_route writes its result back, it leaves the
# vias stacked up to the term in OpenDB. check_drc reads the routing from
# OpenDB, so it must not stack these vias again and must leave the routed
# design unchanged. It checks the stacked vias as it does before routing,
# so the report is the same as in check_drc_top_level_term_twice.
source "helpers.tcl"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_def "top_level_term.def"
read_guides "top_level_term.guide"
set_routing_layers -signal met1-met3
detailed_route -verbose 0

foreach run {1 2} {
  set drc_file [make_result_file check_drc_top_level_term_$run.drc]
  drt::check_drc -output_file $drc_file
  if { [diff_files $drc_file check_drc_top_level_term.drcok] } {
    error "check_drc run $run differs from check_drc_top_level_term.drcok"
  }
}
set def_file [make_result_file check_drc_top_level_term.def]
write_def $def_file
if { [diff_files $def_file top_level_term.defok] } {
  error "write_def after check_drc differs from top_level_term.defok"
}
puts "pass"
