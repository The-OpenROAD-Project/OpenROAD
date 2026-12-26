# check_drc twice before routing on a design whose clk term is above the
# top routing layer. The vias up to the term are stacked once, and both
# reports are the same as after routing (check_drc_top_level_term.drcok).
source "helpers.tcl"
read_lef "sky130hs/sky130hs.tlef"
read_lef "sky130hs/sky130hs_std_cell.lef"
read_def "top_level_term.def"
read_guides "top_level_term.guide"
set_routing_layers -signal met1-met3

foreach run {1 2} {
  set drc_file [make_result_file check_drc_top_level_term_twice_$run.drc]
  drt::check_drc -output_file $drc_file
  if { [diff_files $drc_file check_drc_top_level_term.drcok] } {
    error "check_drc run $run differs from check_drc_top_level_term.drcok"
  }
}
set def_file [make_result_file check_drc_top_level_term_twice.def]
write_def $def_file
if { [diff_files $def_file check_drc_top_level_term_twice.defok] } {
  error "write_def after check_drc differs from check_drc_top_level_term_twice.defok"
}
puts "pass"
