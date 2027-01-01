# defaults
set slew_margin 0
set cap_margin 0
set hold_margin 0
set power_corner "default"
# Scene names; each needs a liberty file in $liberty_files.
set corners {}
# 1 keeps the module hierarchy of the netlist (link_design -hier) and checks
# the hierarchy consistency rules after each stage.
set hierarchical 0
# The stages after which the hierarchy consistency rules are known to be
# violated in a hierarchical flow: a dict of stage name and the most rule
# warnings allowed after that stage.  A stage listed here that has no
# warnings is an error, so the list cannot go stale.
set hier_check_expected_fail {}

# Checks the hierarchy consistency rules in a hierarchical flow and compares
# the number of warnings with hier_check_expected_fail.  Does nothing in a
# flat flow.
proc check_hier_rules { stage } {
  global hierarchical hier_check_expected_fail

  if { !$hierarchical } {
    return
  }
  set warnings [sta::hier_rule_warning_count]
  set expected [dict exists $hier_check_expected_fail $stage]
  if { $warnings == 0 } {
    # The rules hold.  Run the rest of check_axioms: lint and the timing
    # graph check.
    check_axioms
    if { $expected } {
      error "The hierarchy rules hold after $stage, where they are expected\
        to be violated.  Remove $stage from hier_check_expected_fail."
    }
    puts "hierarchy rules after $stage: hold"
    return
  }
  if { !$expected } {
    error "The hierarchy rules are violated after $stage ($warnings warnings)."
  }
  set limit [dict get $hier_check_expected_fail $stage]
  if { $warnings > $limit } {
    error "$warnings hierarchy rule warnings after $stage, more than the\
      $limit allowed."
  }
  puts "hierarchy rules after $stage: $warnings warnings, $limit allowed"
}

proc read_libraries { } {
  global tech_lef std_cell_lef extra_lef
  global liberty_file liberty_files extra_liberty corners

  read_lef $tech_lef
  read_lef $std_cell_lef
  foreach file $extra_lef { read_lef $file }
  if { [llength $corners] > 1 } {
    # Read every file once; define_scene resolves libraries by filename.
    set corner_libs {}
    foreach corner_name $corners {
      set corner_index [lsearch $liberty_files $corner_name]
      if { $corner_index == -1 } {
        error "No liberty file in \$liberty_files for corner $corner_name."
      }
      set liberty_file [lindex $liberty_files [expr $corner_index + 1]]
      if { [lsearch -exact $corner_libs $liberty_file] == -1 } {
        read_liberty $liberty_file
        lappend corner_libs $liberty_file
      }
    }
    foreach file $extra_liberty { read_liberty $file }
    foreach corner_name $corners {
      set corner_index [lsearch $liberty_files $corner_name]
      set liberty_file [lindex $liberty_files [expr $corner_index + 1]]
      define_scene $corner_name -liberty [list $liberty_file {*}$extra_liberty]
    }
    set_scene [lindex $corners 0]
  } else {
    read_liberty $liberty_file
    foreach file $extra_liberty { read_liberty $file }
  }
}

proc have_macros { } {
  set db [::ord::get_db]
  set block [[$db getChip] getBlock]
  foreach inst [$block getInsts] {
    set inst_master [$inst getMaster]
    # BLOCK means MACRO cells
    if { [string match [$inst_master getType] "BLOCK"] } {
      return 1
    }
  }
  return 0
}

proc derate_layer_wire_rc { layer_name corner derate_factor } {
  set layer [[ord::get_db_tech] findLayer $layer_name]
  lassign [rsz::dblayer_wire_rc $layer] r c
  # ohm/meter -> kohm/micron
  set r_ui [expr $r * 1e-3 * 1e-6]
  # F/meter -> fF/micron
  set c_ui [expr $c * 1e+15 * 1e-6]
  set_layer_rc -layer $layer_name -corner $corner \
    -resistance [expr $r_ui * $derate_factor] \
    -capacitance [expr $c_ui * $derate_factor]
}

proc set_all_input_output_delays { { clk_period_factor .2 } } {
  set clk [lindex [all_clocks] 0]
  set period [get_property $clk period]
  set delay [expr $period * $clk_period_factor]
  set_input_delay $delay -clock $clk [delete_from_list [all_inputs] [all_clocks]]
  set_output_delay $delay -clock $clk [delete_from_list [all_outputs] [all_clocks]]
}
