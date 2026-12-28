# The cluster_flops flags reach the clusterer, and each flop's SDC constraints
# and pin names carry over to the tray pins that replace its pins. Netlist and
# activity checks are in mbff_test.
source helpers.tcl

read_lef ./asap7/asap7_tech_1x_201209.lef
read_lef ./SingleBit/asap7sc7p5t_28_L_1x_220121a.lef
read_liberty ./SingleBit/asap7sc7p5t_SEQ_LVT_TT_nldm_220123.lib
read_lef ./4BitTrayH4/asap7sc7p5t_DFFHQNV4X.lef
read_liberty ./4BitTrayH4/asap7sc7p5t_DFFHQNV4X_LVT_TT_nldm_FAKE.lib

read_verilog ./mbff_orig_name.v
link_design tray_test

# Replace registers the field when OpenROAD starts, so a design that was
# clustered in an earlier session still reports original names.
check "orig_name field registered before clustering" {
  expr { [sta::find_report_path_field_abrev orig_name] != "" }
} 1

initialize_floorplan -die_area "0 0 10 10" \
  -core_area "1 1 9 9" \
  -site asap7sc7p5t

place_inst -name ff1 -origin {6 6} -status PLACED
place_inst -name ff2 -origin {4 6} -status PLACED
place_inst -name ff3 -origin {4 4} -status PLACED
place_inst -name ff4 -origin {6 4} -status PLACED

create_clock -name clk -period 1000 [get_ports clk1]
set_input_delay -clock clk 0 [get_ports {d2 d3}]

set_false_path -to [get_pins ff1/D]
set_multicycle_path 2 -setup -from [get_ports d2] -to [get_pins ff2/D]
set_max_delay 500 -through [get_pins ff3/QN] -to [get_ports o3]
set_case_analysis 0 [get_pins ff4/D]
set_max_capacitance 0.1 [get_pins ff2/QN]
set_min_pulse_width 30 [get_pins ff3/D]
set_clock_latency 5 [get_pins ff1/CLK]
set_false_path -from [get_ports d2] -to [get_cells ff1]
set_disable_timing [get_timing_edges -from [get_ports d1] -to [get_pins ff1/D]]

check_error "negative clock power weight" {
  cluster_flops -clock_power_weight -1
} GPL-0115

# The tray's site has no rows yet, so detailed placement could not place it.
tee -quiet -variable log {
  check_error "no tray has a site with rows" { cluster_flops } GPL-0338
}
check "tray on a site without rows is skipped" {
  regexp -line {GPL-0337.* tray masters on site asap7sc7p5t_pg, which has no rows} $log
} 1

make_rows -core_area "1 1 9 9" -site asap7sc7p5t -additional_sites asap7sc7p5t_pg

tee -quiet -variable log {
  cluster_flops -tray_weight 40 -timing_weight 1 -max_split_size 50 -num_paths 0
}
check "flags reach the clusterer" {
  regexp -line {Alpha = 40.0, Beta = 1.0, #paths = 0, max size = 50$} $log
} 1
check "dropped instance and clock pin constraints are reported" {
  regexp -line {GPL-0336.* on instance, CLK of flop ff1 } $log
} 1

# Each tray pin records the flop pin it replaces (orig_name).
set block [ord::get_db_block]
foreach inst [$block getInsts] {
  foreach iterm [$inst getITerms] {
    set prop [odb::dbStringProperty_find $iterm orig_name]
    if { $prop != "NULL" } {
      set tray_pin([$prop getValue]) [$iterm getName /]
    }
  }
}
set flop_pins {ff1/D ff2/D ff3/D ff4/D ff1/QN ff2/QN ff3/QN ff4/QN}
check "every flop pin has a tray pin" { lsort [array names tray_pin] } [lsort $flop_pins]

set sdc_file [make_result_file cluster_flops01.sdc]
write_sdc -no_timestamp $sdc_file
set stream [open $sdc_file]
set sdc [string map {"\\\n" ""} [read $stream]]
close $stream
proc sdc_has { pattern } {
  return [regexp -line -- $pattern $::sdc]
}
check "false path" {
  sdc_has "^set_false_path\\s+-to \\\[get_pins {$tray_pin(ff1/D)}\\\]$"
} 1
check "multicycle path" {
  sdc_has "^set_multicycle_path -setup\\s+-from \\\[get_ports {d2}\\\]\\s+-to\
    \\\[get_pins {$tray_pin(ff2/D)}\\\] 2$"
} 1
check "max delay" {
  sdc_has "^set_max_delay\\s+-through \\\[get_pins {$tray_pin(ff3/QN)}\\\]\\s+-to\
    \\\[get_ports {o3}\\\] 500.0000$"
} 1
check "case analysis" {
  sdc_has "^set_case_analysis 0 \\\[get_pins {$tray_pin(ff4/D)}\\\]$"
} 1
check "max capacitance" {
  sdc_has "^set_max_capacitance 0.1000 \\\[get_pins {$tray_pin(ff2/QN)}\\\]$"
} 1
check "min pulse width" {
  sdc_has "^set_min_pulse_width 30.0000 \\\[get_pins {$tray_pin(ff3/D)}\\\]$"
} 1
check "disabled timing edge" {
  sdc_has "^set_disable_timing \\\[get_timing_edges -from \\\[get_ports {d1}\\\]\
    -to \\\[get_pins {$tray_pin(ff1/D)}\\\]\\\]$"
} 1
check "clock pin latency dropped" { sdc_has "set_clock_latency" } 0
check "instance false path dropped" { sdc_has "get_cells" } 0

# Timing reports show the original pin name next to the tray pin.
set tray_pins [get_pins -of_objects [get_cells _tray_size4_*]]
tee -quiet -variable report [list report_checks -path_delay max \
  -fields {orig_name} -through $tray_pins]
check "report shows the original pin name" {
  expr {
    [regexp {(_tray_size4_\d+/D\d) \(\S+\)[ \t]+(\S+)} $report -> pin orig_name]
    && [info exists tray_pin($orig_name)] && $tray_pin($orig_name) eq $pin
  }
} 1

exit_summary
