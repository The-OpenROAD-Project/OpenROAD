# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2019-2025, The OpenROAD Authors

namespace eval rsz {
proc parse_buffer_cell { keys_var } {
  upvar 1 $keys_var keys
  set buffer_cell "NULL"

  if { [info exists keys(-buffer_cell)] } {
    set buffer_cell_name $keys(-buffer_cell)
    if { $buffer_cell_name ne "" } {
      set buffer_cell [sta::get_lib_cell_error "-buffer_cell" $buffer_cell_name]

      # the lib cell is a buffer?
      if { $buffer_cell ne "NULL" && ![get_property $buffer_cell is_buffer] } {
        utl::error RSZ 211 "[get_name $buffer_cell] is not a buffer."
      }
    }
  }
  return $buffer_cell
}

# The keys a command cannot do without.
proc check_required_keys { keys_var required_keys } {
  upvar 1 $keys_var keys
  foreach required_key $required_keys {
    if { ![info exists keys($required_key)] } {
      utl::error RSZ 3203 "$required_key is required."
    }
  }
}

# -delay_levels of the delay estimator accuracy reports: 0, 1 or 2.
proc check_delay_levels { delay_levels } {
  if { ![string is integer -strict $delay_levels] } {
    utl::error RSZ 3206 "-delay_levels must be an integer."
  }
  if { $delay_levels < 0 || $delay_levels > 2 } {
    utl::error RSZ 3207 "-delay_levels must be 0, 1, or 2."
  }
}

# namespace eval rsz
}

sta::define_cmd_args "set_dont_use" {lib_cells}

proc set_dont_use { args } {
  sta::parse_key_args "set_dont_use" args keys {} flags {}
  set_dont_use_cmd "set_dont_use" $args 1
}

sta::define_cmd_args "unset_dont_use" {lib_cells}

proc unset_dont_use { args } {
  sta::parse_key_args "unset_dont_use" args keys {} flags {}
  set_dont_use_cmd "unset_dont_use" $args 0
}

sta::define_cmd_args "reset_dont_use" {}

proc reset_dont_use { args } {
  sta::parse_key_args "reset_dont_use" args keys {} flags {}
  rsz::reset_dont_use
}

proc set_dont_use_cmd { cmd cmd_args dont_use } {
  sta::check_argc_eq1 $cmd $cmd_args
  foreach lib_cell [sta::get_lib_cells_arg $cmd [lindex $cmd_args 0] sta::sta_warn] {
    rsz::set_dont_use $lib_cell $dont_use
  }
}

sta::define_cmd_args "set_dont_touch" {nets_instances}

proc set_dont_touch { args } {
  sta::parse_key_args "set_dont_touch" args keys {} flags {}
  set_dont_touch_cmd "set_dont_touch" $args 1
}

sta::define_cmd_args "unset_dont_touch" {nets_instances}

proc unset_dont_touch { args } {
  sta::parse_key_args "unset_dont_touch" args keys {} flags {}
  set_dont_touch_cmd "unset_dont_touch" $args 0
}

proc set_dont_touch_cmd { cmd cmd_args dont_touch } {
  sta::check_argc_eq1 $cmd $cmd_args
  sta::parse_inst_net_arg [lindex $cmd_args 0] insts nets
  foreach inst $insts {
    rsz::set_dont_touch_instance $inst $dont_touch
  }
  foreach net $nets {
    rsz::set_dont_touch_net $net $dont_touch
  }
}

sta::define_cmd_args "report_dont_use" {}

proc report_dont_use { args } {
  sta::parse_key_args "report_dont_use" args keys {} flags {}
  sta::check_argc_eq0 "report_dont_use" $args

  rsz::report_dont_use
}

sta::define_cmd_args "report_dont_touch" {}

proc report_dont_touch { args } {
  sta::parse_key_args "report_dont_touch" args keys {} flags {}
  sta::check_argc_eq0 "report_dont_touch" $args

  rsz::report_dont_touch
}

sta::define_cmd_args "buffer_ports" {[-inputs] [-outputs]\
                                     [-max_utilization util]\
                                     [-buffer_cell buf_cell]\
                                     [-verbose]}

proc buffer_ports { args } {
  sta::parse_key_args "buffer_ports" args \
    keys {-buffer_cell -max_utilization} \
    flags {-inputs -outputs -verbose}

  set buffer_inputs [info exists flags(-inputs)]
  set buffer_outputs [info exists flags(-outputs)]
  if { !$buffer_inputs && !$buffer_outputs } {
    set buffer_inputs 1
    set buffer_outputs 1
  }

  set verbose [info exists flags(-verbose)]

  sta::check_argc_eq0 "buffer_ports" $args

  rsz::set_max_utilization [rsz::parse_max_util keys]
  set buffer_cell [rsz::parse_buffer_cell keys]

  if { $buffer_inputs } {
    rsz::buffer_inputs $buffer_cell $verbose
  }
  if { $buffer_outputs } {
    rsz::buffer_outputs $buffer_cell $verbose
  }
}

sta::define_cmd_args "remove_buffers" { instances }

proc remove_buffers { args } {
  sta::parse_key_args "remove_buffers" args keys {} flags {}
  set insts [get_cells $args]
  if { [llength $args] > 0 && [llength $insts] == 0 } {
    utl::error RSZ 3248 "No instances matched '[join $args {, }]'."
  }
  rsz::remove_buffers_cmd $insts
}

sta::define_cmd_args "balance_row_usage" {}

proc balance_row_usage { args } {
  sta::parse_key_args "balance_row_usage" args keys {} flags {}
  sta::check_argc_eq0 "balance_row_usage" $args
  rsz::balance_row_usage_cmd
}

sta::define_cmd_args "repair_design" {[-max_wire_length max_wire_length] \
                                      [-max_utilization util] \
                                      [-slew_margin slack_margin] \
                                      [-cap_margin cap_margin] \
                                      [-buffer_gain gain] \
                                      [-pre_placement] \
                                      [-match_cell_footprint] \
                                      [-reroute] \
                                      [-verbose]}

proc repair_design { args } {
  sta::parse_key_args "repair_design" args \
    keys {-max_wire_length -max_utilization -slew_margin -cap_margin -buffer_gain} \
    flags {-match_cell_footprint -verbose -pre_placement -reroute}

  set max_wire_length [rsz::parse_max_wire_length keys]
  set slew_margin [rsz::parse_percent_margin_arg "-slew_margin" keys]
  set cap_margin [rsz::parse_percent_margin_arg "-cap_margin" keys]

  set pre_placement [info exists flags(-pre_placement)]
  if { [info exists keys(-buffer_gain)] } {
    set pre_placement true
    utl::warn "RSZ" 149 "-buffer_gain is deprecated"
  }
  rsz::set_max_utilization [rsz::parse_max_util keys]

  sta::check_argc_eq0 "repair_design" $args
  est::check_parasitics
  set max_wire_length [rsz::check_max_wire_length $max_wire_length false]
  set match_cell_footprint [info exists flags(-match_cell_footprint)]
  set verbose [info exists flags(-verbose)]
  set reroute [info exists flags(-reroute)]
  rsz::repair_design_cmd $max_wire_length $slew_margin $cap_margin \
    $pre_placement $match_cell_footprint $reroute $verbose
}

sta::define_cmd_args "repair_clock_nets" {[-max_wire_length max_wire_length]}

proc repair_clock_nets { args } {
  sta::parse_key_args "repair_clock_nets" args \
    keys {-max_wire_length} \
    flags {}

  set max_wire_length [rsz::parse_max_wire_length keys]


  sta::check_argc_eq0 "repair_clock_nets" $args
  est::check_parasitics
  set max_wire_length [rsz::check_max_wire_length $max_wire_length true]
  rsz::repair_clk_nets_cmd $max_wire_length
}

sta::define_cmd_args "repair_clock_inverters" {}

proc repair_clock_inverters { args } {
  sta::parse_key_args "repair_clock_inverters" args keys {} flags {}
  sta::check_argc_eq0 "repair_clock_inverters" $args
  rsz::repair_clk_inverters_cmd
}

sta::define_cmd_args "repair_tie_fanout" {lib_port\
                                         [-separation dist]\
                                         [-max_fanout fanout]\
                                         [-verbose]}

proc repair_tie_fanout { args } {
  sta::parse_key_args "repair_tie_fanout" args keys {-separation -max_fanout} \
    flags {-verbose}

  set separation 0
  if { [info exists keys(-separation)] } {
    set separation $keys(-separation)
    sta::check_positive_float "-separation" $separation
    set separation [sta::distance_ui_sta $separation]
  }
  set verbose [info exists flags(-verbose)]

  sta::check_argc_eq1 "repair_tie_fanout" $args
  set lib_port [lindex $args 0]
  if { ![sta::is_object $lib_port] } {
    set lib_port [get_lib_pins [lindex $args 0]]
    if { [llength $lib_port] > 1 } {
      # multiple libraries match the lib port arg; use any
      set lib_port [lindex $lib_port 0]
    }
  }
  if { $lib_port != "" } {
    rsz::repair_tie_fanout_cmd $lib_port $separation $verbose
  }
}


# -max_passes is for developer debugging so intentionally not documented
# in define_cmd_args
sta::define_cmd_args "repair_timing" {[-setup] [-hold] [-repair_power]\
                                        [-recover_power percent_of_paths_with_slack]\
                                        [-vt_budget {lib_cells percent ...}]\
                                        [-setup_margin setup_margin]\
                                        [-hold_margin hold_margin]\
                                        [-slack_margin slack_margin]\
                                        [-libraries libs]\
                                        [-allow_setup_violations]\
                                        [-sequence move_list]\
                                        [-phases phases]\
                                        [-path_group path_group]\
                                        [-skip_pin_swap]\
                                        [-skip_gate_cloning]\
                                        [-skip_size_down]\
                                        [-skip_buffering]\
                                        [-skip_buffer_removal]\
                                        [-skip_buffer_to_inverters]\
                                        [-skip_last_gasp]\
                                        [-skip_vt_swap]\
                                        [-skip_crit_vt_swap]\
                                        [-skip_crpr]\
                                        [-effort low|medium|high]\
                                        [-profile_mode mode]\
                                        [-profile_dir dir]\
                                        [-repair_tns tns_end_percent]\
                                        [-max_passes passes]\
                                        [-max_iterations iterations]\
                                        [-max_buffer_percent buffer_percent]\
                                        [-max_utilization util] \
                                        [-match_cell_footprint] \
                                        [-max_repairs_per_pass max_repairs_per_pass]\
                                        [-verbose]}

proc repair_timing { args } {
  # `-phases` is the public spelling listed in -help / define_cmd_args.
  # `-policy` and `-policies` are accepted-but-undocumented aliases for the
  # same phase sequence; only one of the three may be supplied per call.
  sta::parse_key_args "repair_timing" args \
    keys {-setup_margin -hold_margin -slack_margin -vt_budget \
            -libraries -max_utilization -max_buffer_percent -sequence \
            -phases -policy -policies -path_group -effort \
            -profile_mode -profile_dir \
            -recover_power -repair_tns -max_passes -max_iterations -max_repairs_per_pass} \
    flags {-setup -hold -repair_power -allow_setup_violations -skip_pin_swap -skip_gate_cloning \
             -skip_size_down -skip_buffering -skip_buffer_removal -skip_buffer_to_inverters \
             -skip_last_gasp -skip_vt_swap -skip_crit_vt_swap -skip_crpr \
             -match_cell_footprint -verbose}

  if { [info exists keys(-libraries)] } {
    utl::warn RSZ 63 "-libraries is deprecated and its value is ignored."
  }

  set setup [info exists flags(-setup)]
  set hold [info exists flags(-hold)]
  set repair_power [info exists flags(-repair_power)]

  if { !$setup && !$hold && !$repair_power } {
    set setup 1
    set hold 1
  }

  if { [info exists keys(-slack_margin)] } {
    utl::warn RSZ 76 "-slack_margin is deprecated. Use -setup_margin/-hold_margin"
    if { !$setup && $hold } {
      set setup_margin 0.0
      set hold_margin [rsz::parse_time_margin_arg "-slack_margin" keys]
    } else {
      set setup_margin [rsz::parse_time_margin_arg "-slack_margin" keys]
      set hold_margin 0.0
    }
  } else {
    set setup_margin [rsz::parse_time_margin_arg "-setup_margin" keys]
    set hold_margin [rsz::parse_time_margin_arg "-hold_margin" keys]
  }

  if { [info exists keys(-sequence)] } {
    set sequence $keys(-sequence)
  } else {
    set sequence ""
  }

  # Resolve -phases / -policy / -policies aliases to a single `phases` value.
  # All three carry identical semantics; rejecting more than one prevents
  # silent precedence surprises if the user mixes spellings.
  set phases ""
  set phase_alias_count 0
  foreach alias_key {-phases -policy -policies} {
    if { [info exists keys($alias_key)] } {
      incr phase_alias_count
      set phases $keys($alias_key)
    }
  }
  if { $phase_alias_count > 1 } {
    utl::error RSZ 222 \
      "specify at most one of -phases / -policy / -policies"
  }

  set hold_phases ""
  if { !$setup && !$hold } {
    if { $phases ne "" } {
      utl::warn RSZ 3293 "-phases has no effect without -setup or -hold."
    }
  } elseif { !$setup && $hold } {
    set hold_phases $phases
    set phases ""
  } elseif { $setup && $hold && $phases ne "" } {
    # Combined setup+hold call: select PARALLEL_EVAL for hold when -phases
    # includes PARALLEL_EVAL; otherwise keep legacy hold repair.
    if { [lsearch -exact [string toupper $phases] "PARALLEL_EVAL"] != -1 } {
      set hold_phases "PARALLEL_EVAL"
    }
  }

  # Unknown names warn and resolve to "", which repairs every path group.
  set path_group ""
  if { [info exists keys(-path_group)] } {
    set path_group [rsz::resolve_path_group $keys(-path_group)]
  }

  set allow_setup_violations [info exists flags(-allow_setup_violations)]
  set skip_pin_swap [info exists flags(-skip_pin_swap)]
  set skip_gate_cloning [info exists flags(-skip_gate_cloning)]
  set skip_size_down_fanout [info exists flags(-skip_size_down)]
  set skip_buffering [info exists flags(-skip_buffering)]
  set skip_buffer_removal [info exists flags(-skip_buffer_removal)]
  set skip_buffer_to_inverters [info exists flags(-skip_buffer_to_inverters)]
  set skip_last_gasp [info exists flags(-skip_last_gasp)]
  set skip_vt_swap [info exists flags(-skip_vt_swap)]
  set skip_crit_vt_swap [info exists flags(-skip_crit_vt_swap)]
  set skip_crpr [info exists flags(-skip_crpr)]
  set effort "high"
  if { [info exists keys(-effort)] } {
    set effort $keys(-effort)
    if { !$setup || [lsearch -exact [string toupper $phases] "PARALLEL_EVAL"] == -1 } {
      utl::warn RSZ 3244 \
        "-effort has no effect unless setup repair uses -phases PARALLEL_EVAL."
    }
  }
  # Setup repair profiler level and output directory; 0 writes nothing.
  set profile_mode 0
  if { [info exists keys(-profile_mode)] } {
    set profile_mode $keys(-profile_mode)
    sta::check_integer "-profile_mode" $profile_mode
  }
  set profile_dir ""
  if { [info exists keys(-profile_dir)] } {
    set profile_dir $keys(-profile_dir)
    if { $profile_mode == 0 } {
      utl::warn RSZ 3245 "-profile_dir has no effect without -profile_mode."
    }
  }
  rsz::set_max_utilization [rsz::parse_max_util keys]
  set max_buffer_percent 20
  if { [info exists keys(-max_buffer_percent)] } {
    set max_buffer_percent $keys(-max_buffer_percent)
    sta::check_percent "-max_buffer_percent" $max_buffer_percent
  }
  set max_buffer_percent [expr $max_buffer_percent / 100.0]

  set repair_tns_end_percent 1.0
  if { [info exists keys(-repair_tns)] } {
    set repair_tns_end_percent $keys(-repair_tns)
    sta::check_percent "-repair_tns" $repair_tns_end_percent
    set repair_tns_end_percent [expr $repair_tns_end_percent / 100.0]
  }

  set recover_power_percent -1
  if { [info exists keys(-recover_power)] } {
    set recover_power_percent $keys(-recover_power)
    sta::check_percent "-recover_power" $recover_power_percent
    set recover_power_percent [expr $recover_power_percent / 100.0]
  }
  if { $recover_power_percent >= 0 && $repair_power } {
    utl::error RSZ 3273 "-recover_power and -repair_power cannot be used together."
  }
  set vt_budget_cells {}
  set vt_budget_groups {}
  set vt_budget_percents {}
  if { [info exists keys(-vt_budget)] } {
    if { !$repair_power } {
      utl::warn RSZ 3274 "-vt_budget has no effect without -repair_power."
    } else {
      rsz::parse_vt_budget keys vt_budget_cells vt_budget_groups vt_budget_percents
    }
  }

  set verbose 0
  if { [info exists flags(-verbose)] } {
    set verbose 1
  }

  set max_passes 10000
  if { [info exists keys(-max_passes)] } {
    set max_passes $keys(-max_passes)
  }

  set max_iterations -1
  if { [info exists keys(-max_iterations)] } {
    set max_iterations $keys(-max_iterations)
  }

  set match_cell_footprint [info exists flags(-match_cell_footprint)]

  set max_repairs_per_pass 1
  if { [info exists keys(-max_repairs_per_pass)] } {
    set max_repairs_per_pass $keys(-max_repairs_per_pass)
  }
  # The pass options drive the per-endpoint policies only.
  if { [info exists keys(-max_passes)] || [info exists keys(-max_repairs_per_pass)] } {
    set active_phases {}
    if { $setup } {
      if { $phases ne "" } {
        lappend active_phases {*}[string toupper $phases]
      } else {
        lappend active_phases "LEGACY"
      }
    }
    if { $hold } {
      if { $hold_phases ne "" } {
        lappend active_phases {*}[string toupper $hold_phases]
      } else {
        lappend active_phases "LEGACY"
      }
    }
    set has_pass_phase 0
    foreach phase $active_phases {
      if { $phase ne "PARALLEL_EVAL" } {
        set has_pass_phase 1
        break
      }
    }
    if { [llength $active_phases] > 0 && !$has_pass_phase } {
      utl::warn RSZ 3246 \
        "-max_passes and -max_repairs_per_pass have no effect on the PARALLEL_EVAL policy."
    }
  }

  sta::check_argc_eq0 "repair_timing" $args
  est::check_parasitics

  set recovered_power 0
  set repaired_setup 0
  set repaired_hold 0
  if { $recover_power_percent >= 0 } {
    set recovered_power [rsz::recover_power $recover_power_percent $match_cell_footprint $verbose]
  } else {
    # Restore the command-entry CRPR setting after setup and hold repair.
    set entry_crpr_enabled [sta::crpr_enabled]
    set repair_crpr_enabled [expr { $entry_crpr_enabled && !$skip_crpr }]
    try {
      if { $setup } {
        if { $skip_crpr } {
          utl::info RSZ 225 "CRPR disabled during setup repair."
        }
        if { [sta::crpr_enabled] != $repair_crpr_enabled } {
          sta::set_crpr_enabled $repair_crpr_enabled
        }
        set repaired_setup [rsz::repair_setup $setup_margin $repair_tns_end_percent $max_passes \
          $max_iterations $max_repairs_per_pass $match_cell_footprint $verbose \
          $sequence $phases $path_group \
          $skip_pin_swap $skip_gate_cloning $skip_size_down_fanout $skip_buffering \
          $skip_buffer_removal $skip_buffer_to_inverters $skip_last_gasp $skip_vt_swap \
          $skip_crit_vt_swap $effort $profile_mode $profile_dir]
      }
      if { $hold } {
        if { $skip_crpr } {
          utl::info RSZ 226 "CRPR disabled during hold repair."
        }
        if { [sta::crpr_enabled] != $repair_crpr_enabled } {
          sta::set_crpr_enabled $repair_crpr_enabled
        }
        set repaired_hold [rsz::repair_hold $setup_margin $hold_margin \
          $allow_setup_violations $max_buffer_percent $max_passes \
          $max_iterations $match_cell_footprint $verbose $path_group \
          $hold_phases $skip_vt_swap $skip_buffering $profile_mode $profile_dir]
      }
      if { $repair_power } {
        rsz::repair_power_cmd $setup_margin $hold_margin \
          $vt_budget_cells $vt_budget_groups $vt_budget_percents $verbose
      }
    } finally {
      if { [sta::crpr_enabled] != $entry_crpr_enabled } {
        sta::set_crpr_enabled $entry_crpr_enabled
      }
    }
  }

  return [expr $recovered_power || $repaired_setup || $repaired_hold]
}

################################################################

sta::define_cmd_args "report_design_area" {}

proc report_design_area { args } {
  sta::parse_key_args "report_design_area" args keys {} flags {}
  set util [format %.0f [expr [rsz::utilization] * 100]]
  set area [format %.0f [expr [rsz::design_area] * 1e6 * 1e6]]
  utl::report "Design area ${area} um^2 ${util}% utilization."
}

sta::define_cmd_args "report_placement_density" {[-region {x1 y1 x2 y2}]}

proc report_placement_density { args } {
  sta::parse_key_args "report_placement_density" args keys {-region} flags {}
  sta::check_argc_eq0 "report_placement_density" $args

  set block [ord::get_db_block]
  if { $block == "NULL" } {
    utl::error RSZ 3214 "No design block found."
  }

  if { [info exists keys(-region)] } {
    set region $keys(-region)
    if { [llength $region] != 4 } {
      utl::error RSZ 3215 "-region requires 4 values: x1 y1 x2 y2."
    }
    lassign $region x1 y1 x2 y2
    foreach { name value } [list x1 $x1 y1 $y1 x2 $x2 y2 $y2] {
      sta::check_float $name $value
    }
    set x1 [ord::microns_to_dbu $x1]
    set y1 [ord::microns_to_dbu $y1]
    set x2 [ord::microns_to_dbu $x2]
    set y2 [ord::microns_to_dbu $y2]
  } else {
    # The core, since that is the only place a cell can go.
    set core [$block getCoreArea]
    set x1 [$core xMin]
    set y1 [$core yMin]
    set x2 [$core xMax]
    set y2 [$core yMax]
  }

  rsz::report_placement_density_cmd $x1 $y1 $x2 $y2
}

sta::define_cmd_args "report_floating_nets" {[-verbose] [> filename] [>> filename]}

sta::proc_redirect report_floating_nets {
  sta::parse_key_args "report_floating_nets" args keys {} flags {-verbose}

  set verbose [info exists flags(-verbose)]
  set floating_nets [rsz::find_floating_nets]
  set floating_pins [rsz::find_floating_pins]
  set floating_net_count [llength $floating_nets]
  set floating_pin_count [llength $floating_pins]
  if { $floating_net_count > 0 } {
    utl::warn RSZ 20 "found $floating_net_count floating nets."
    if { $verbose } {
      foreach net $floating_nets {
        utl::report " [get_full_name $net]"
      }
    }
  }
  if { $floating_pin_count > 0 } {
    utl::warn RSZ 95 "found $floating_pin_count floating pins."
    if { $verbose } {
      foreach pin $floating_pins {
        utl::report " [get_full_name $pin]"
      }
    }
  }

  utl::metric_integer "timing__drv__floating__nets" $floating_net_count
  utl::metric_integer "timing__drv__floating__pins" $floating_pin_count
}

sta::define_cmd_args "report_overdriven_nets" {[-include_parallel_driven] \
                                               [-verbose] \
                                               [> filename] \
                                               [>> filename]}

sta::proc_redirect report_overdriven_nets {
  sta::parse_key_args "report_overdriven_nets" args \
    keys {} \
    flags {-verbose -include_parallel_driven}

  set verbose [info exists flags(-verbose)]
  set overdriven_nets [rsz::find_overdriven_nets [info exists flags(-include_parallel_driven)]]
  set overdriven_net_count [llength $overdriven_nets]
  if { $overdriven_net_count > 0 } {
    utl::warn RSZ 24 "found $overdriven_net_count overdriven nets."
    if { $verbose } {
      foreach net $overdriven_nets {
        utl::report " [get_full_name $net]"
      }
    }
  }

  utl::metric_integer "timing__drv__overdriven__nets" $overdriven_net_count
}

sta::define_cmd_args "report_long_wires" {count [> filename] [>> filename]} ;# checker off

sta::proc_redirect report_long_wires {
  global sta_report_default_digits

  sta::parse_key_args "report_long_wires" args keys {-digits} flags {};# checker off

  set digits $sta_report_default_digits
  if { [info exists keys(-digits)] } {
    set digits $keys(-digits)
  }

  sta::check_argc_eq1 "report_long_wires" $args
  set count [lindex $args 0]
  rsz::report_long_wires_cmd $count $digits
}

sta::define_cmd_args "eliminate_dead_logic" {} ;# checker off
proc eliminate_dead_logic { } {
  rsz::eliminate_dead_logic_cmd 1
}

namespace eval rsz {
proc get_block { } {
  set db [ord::get_db]
  if { $db eq "NULL" } {
    utl::error "RSZ" 200 "db needs to be defined for set_opt_config and related commands."
  }
  set chip [$db getChip]
  if { $chip eq "NULL" } {
    utl::error "RSZ" 201 "chip needs to be defined for set_opt_config and related commands."
  }
  set block [$chip getBlock]
  if { $block eq "NULL" } {
    utl::error "RSZ" 202 "block needs to be defined for set_opt_config and related commands."
  }
  return $block
}

proc set_positive_double_prop { value opt_name prop_name } {
  sta::check_positive_float $opt_name $value
  set block [get_block]
  set prop [odb::dbDoubleProperty_find $block $prop_name]
  if { $prop eq "NULL" } {
    odb::dbDoubleProperty_create $block $prop_name $value
  } else {
    $prop setValue $value
  }
}

proc set_boolean_prop { value opt_name prop_name } {
  if { ![string is boolean $value] } {
    utl::error "RSZ" 209 \
      "$opt_name argument should be Boolean"
  }
  set block [get_block]
  set prop [odb::dbBoolProperty_find $block $prop_name]
  if { $prop eq "NULL" } {
    odb::dbBoolProperty_create $block $prop_name $value
  } else {
    $prop setValue $value
  }
}

proc clear_double_prop { name } {
  set block [get_block]
  set prop [odb::dbDoubleProperty_find $block $name]
  if { $prop ne "NULL" && $prop ne "" } {
    odb::dbProperty_destroy $prop
  }
}

proc clear_bool_prop { name } {
  set block [get_block]
  set prop [odb::dbBoolProperty_find $block $name]
  if { $prop ne "NULL" && $prop ne "" } {
    odb::dbProperty_destroy $prop
  }
}

proc set_double_prop { value opt_name prop_name } {
  sta::check_float $opt_name $value
  set block [get_block]
  set prop [odb::dbDoubleProperty_find $block $prop_name]
  if { $prop eq "NULL" } {
    odb::dbDoubleProperty_create $block $prop_name $value
  } else {
    $prop setValue $value
  }
}

proc set_positive_int_prop { value opt_name prop_name } {
  sta::check_positive_integer $opt_name $value
  set block [get_block]
  set prop [odb::dbIntProperty_find $block $prop_name]
  if { $prop eq "NULL" } {
    odb::dbIntProperty_create $block $prop_name $value
  } else {
    $prop setValue $value
  }
}

proc set_string_prop { value opt_name prop_name allowed } {
  if { [lsearch -exact $allowed $value] < 0 } {
    utl::error "RSZ" 417 \
      "$opt_name argument '$value' is not one of: [join $allowed {, }]"
  }
  set block [get_block]
  set prop [odb::dbStringProperty_find $block $prop_name]
  if { $prop eq "NULL" } {
    odb::dbStringProperty_create $block $prop_name $value
  } else {
    $prop setValue $value
  }
}

proc clear_int_prop { name } {
  set block [get_block]
  set prop [odb::dbIntProperty_find $block $name]
  if { $prop ne "NULL" && $prop ne "" } {
    odb::dbProperty_destroy $prop
  }
}

proc clear_string_prop { name } {
  set block [get_block]
  set prop [odb::dbStringProperty_find $block $name]
  if { $prop ne "NULL" && $prop ne "" } {
    odb::dbProperty_destroy $prop
  }
}
}

sta::define_cmd_args "set_opt_config" { [-limit_sizing_area] \
                                          [-limit_sizing_leakage] \
                                          [-keep_sizing_site] \
                                          [-keep_sizing_vt] \
                                          [-sizing_area_limit] \
                                          [-sizing_leakage_limit] \
                                          [-set_early_sizing_cap_ratio] \
                                          [-set_early_buffer_sizing_cap_ratio] \
                                          [-disable_buffer_pruning] \
                                          [-rebuffer_size_driver] }

proc set_opt_config { args } {
  sta::parse_key_args "set_opt_config" args \
    keys {-limit_sizing_area -limit_sizing_leakage -sizing_area_limit \
      -sizing_leakage_limit -keep_sizing_site -keep_sizing_vt -disable_buffer_pruning \
      -set_early_sizing_cap_ratio -set_early_buffer_sizing_cap_ratio \
      -rebuffer_size_driver} flags {}

  set area_limit "NULL"
  if { [info exists keys(-limit_sizing_area)] } {
    set area_limit $keys(-limit_sizing_area)
  } elseif { [info exists keys(-sizing_area_limit)] } {
    set area_limit $keys(-sizing_area_limit)
  }
  if { $area_limit ne "NULL" } {
    rsz::set_positive_double_prop \
      $area_limit "-sizing_area_limit" "limit_sizing_area"
    utl::info RSZ 100 \
      "Cells with area > ${area_limit}X current cell will not be considered for sizing"
  }

  set leakage_limit "NULL"
  if { [info exists keys(-limit_sizing_leakage)] } {
    set leakage_limit $keys(-limit_sizing_leakage)
  } elseif { [info exists keys(-sizing_leakage_limit)] } {
    set leakage_limit $keys(-sizing_leakage_limit)
  }
  if { $leakage_limit ne "NULL" } {
    rsz::set_positive_double_prop \
      $leakage_limit "-sizing_leakage_limit" "limit_sizing_leakage"
    utl::info RSZ 101 \
      "Cells with leakage > ${leakage_limit}X current cell will not be considered for sizing"
  }

  if { [info exists keys(-keep_sizing_site)] } {
    rsz::set_boolean_prop $keys(-keep_sizing_site) "-keep_sizing_site" "keep_sizing_site"
    utl::info RSZ 104 \
      "Cell's site will be preserved for sizing"
  }

  if { [info exists keys(-keep_sizing_vt)] } {
    rsz::set_boolean_prop $keys(-keep_sizing_vt) "-keep_sizing_vt" "keep_sizing_vt"
    utl::info RSZ 106 \
      "Cell's VT type will be preserved for sizing"
  }

  if { [info exists keys(-set_early_sizing_cap_ratio)] } {
    set value $keys(-set_early_sizing_cap_ratio)
    rsz::set_positive_double_prop $value "-set_early_sizing_cap_ratio" "early_sizing_cap_ratio"
    utl::info RSZ 145 \
      "Early cell sizing will use capacitance ratio of value $value"
  }

  if { [info exists keys(-set_early_buffer_sizing_cap_ratio)] } {
    set value $keys(-set_early_buffer_sizing_cap_ratio)
    rsz::set_positive_double_prop $value "-set_early_buffer_sizing_cap_ratio" \
      "early_buffer_sizing_cap_ratio"
    utl::info RSZ 147 \
      "Early buffer sizing will use capacitance ratio of value $value"
  }

  if { [info exists keys(-disable_buffer_pruning)] } {
    set disable_val $keys(-disable_buffer_pruning)
    rsz::set_boolean_prop $disable_val "-disable_buffer_pruning" \
      "disable_buffer_pruning"
    if { $disable_val } {
      utl::info RSZ 165 \
        "Buffer pruning will be disabled to enable all buffers for repair_design and repair_timing"
    } else {
      utl::info RSZ 167 \
        "Buffer pruning will be enabled for repair_design and repair_timing"
    }
  }

  if { [info exists keys(-rebuffer_size_driver)] } {
    set value $keys(-rebuffer_size_driver)
    rsz::set_boolean_prop $value "-rebuffer_size_driver" "rebuffer_size_driver"
    if { $value } {
      utl::info RSZ 173 \
        "Rebuffering will size drivers together with buffer trees"
    } else {
      utl::info RSZ 174 \
        "Rebuffering will not size drivers"
    }
  }
}

sta::define_cmd_args "reset_opt_config" { [-limit_sizing_area] \
                                            [-limit_sizing_leakage] \
                                            [-keep_sizing_site] \
                                            [-keep_sizing_vt] \
                                            [-sizing_area_limit] \
                                            [-sizing_leakage_limit] \
                                            [-set_early_sizing_cap_ratio] \
                                            [-set_early_buffer_sizing_cap_ratio] \
                                            [-disable_buffer_pruning] \
                                            [-rebuffer_size_driver] }

proc reset_opt_config { args } {
  sta::parse_key_args "reset_opt_config" args \
    keys {} flags {-limit_sizing_area -limit_sizing_leakage -keep_sizing_site \
                     -sizing_area_limit -sizing_leakage_limit -keep_sizing_vt \
                     -set_early_sizing_cap_ratio -set_early_buffer_sizing_cap_ratio \
                     -disable_buffer_pruning -rebuffer_size_driver}
  set reset_all [expr { [array size flags] == 0 }]

  if {
    $reset_all || [info exists flags(-limit_sizing_area)]
    || [info exists flags(-sizing_area_limit)]
  } {
    rsz::clear_double_prop "limit_sizing_area"
    utl::info RSZ 102 "Cell sizing restriction based on area has been removed."
  }
  if {
    $reset_all || [info exists flags(-limit_sizing_leakage)]
    || [info exists flags(-sizing_leakage_limit)]
  } {
    rsz::clear_double_prop "limit_sizing_leakage"
    utl::info RSZ 103 "Cell sizing restriction based on leakage has been removed."
  }
  if { $reset_all || [info exists flags(-keep_sizing_site)] } {
    rsz::clear_bool_prop "keep_sizing_site"
    utl::info RSZ 105 "Cell sizing restriction based on site has been removed."
  }
  if { $reset_all || [info exists flags(-keep_sizing_vt)] } {
    rsz::clear_bool_prop "keep_sizing_vt"
    utl::info RSZ 107 "Cell sizing restriction based on VT type has been removed."
  }
  if { $reset_all || [info exists flags(-set_early_sizing_cap_ratio)] } {
    rsz::clear_double_prop "early_sizing_cap_ratio"
    utl::info RSZ 146 "Capacitance ratio for early cell sizing has been unset."
  }
  if { $reset_all || [info exists flags(-set_early_buffer_sizing_cap_ratio)] } {
    rsz::clear_double_prop "early_buffer_sizing_cap_ratio"
    utl::info RSZ 148 "Capacitance ratio for early buffer sizing has been unset."
  }
  if { $reset_all || [info exists flags(-disable_buffer_pruning)] } {
    rsz::clear_bool_prop "disable_buffer_pruning"
    utl::info RSZ 166 "Buffer pruning has been enabled."
  }
  if { $reset_all || [info exists flags(-rebuffer_size_driver)] } {
    rsz::clear_bool_prop "rebuffer_size_driver"
    utl::info RSZ 175 "Driver sizing during rebuffering has been disabled."
  }
}

sta::define_cmd_args "report_opt_config" {}

proc report_opt_config { args } {
  sta::parse_key_args "report_opt_config" args keys {} flags {}
  set block [rsz::get_block]

  set area_limit_value "undefined"
  set area_limit [odb::dbDoubleProperty_find $block "limit_sizing_area"]
  if { $area_limit ne "NULL" && $area_limit ne "" } {
    set area_limit_value [$area_limit getValue]
  }

  set leakage_limit_value "undefined"
  set leakage_limit [odb::dbDoubleProperty_find $block "limit_sizing_leakage"]
  if { $leakage_limit ne "NULL" && $leakage_limit ne "" } {
    set leakage_limit_value [$leakage_limit getValue]
  }

  set keep_site_value "false"
  set keep_site [odb::dbBoolProperty_find $block "keep_sizing_site"]
  if { $keep_site ne "NULL" && $keep_site ne "" } {
    set keep_site_result [$keep_site getValue]
    set keep_site_value [expr { $keep_site_result ? "true" : "false" }]
  }

  set keep_sizing_vt "false"
  set keep_vt [odb::dbBoolProperty_find $block "keep_sizing_vt"]
  if { $keep_vt ne "NULL" && $keep_vt ne "" } {
    set keep_vt_value [$keep_vt getValue]
    set keep_sizing_vt [expr { $keep_vt_value ? "true" : "false" }]
  }

  set sizing_cap_ratio "unset"
  set cap_ratio_prop [odb::dbDoubleProperty_find $block "early_sizing_cap_ratio"]
  if { $cap_ratio_prop ne "NULL" && $cap_ratio_prop ne "" } {
    set sizing_cap_ratio [$cap_ratio_prop getValue]
  }

  set buffer_cap_ratio "unset"
  set buffer_cap_ratio_prop [odb::dbDoubleProperty_find $block "early_buffer_sizing_cap_ratio"]
  if { $buffer_cap_ratio_prop ne "NULL" && $buffer_cap_ratio_prop ne "" } {
    set buffer_cap_ratio [$buffer_cap_ratio_prop getValue]
  }

  set disable_buffer_pruning "false"
  set no_buffer_pruning [odb::dbBoolProperty_find $block "disable_buffer_pruning"]
  if { $no_buffer_pruning ne "NULL" && $no_buffer_pruning ne "" } {
    set no_buffer_pruning_value [$no_buffer_pruning getValue]
    set disable_buffer_pruning [expr { $no_buffer_pruning_value ? "true" : "false" }]
  }

  set rebuffer_size_driver "false"
  set size_driver_prop [odb::dbBoolProperty_find $block "rebuffer_size_driver"]
  if { $size_driver_prop ne "NULL" && $size_driver_prop ne "" } {
    set size_driver_value [$size_driver_prop getValue]
    set rebuffer_size_driver [expr { $size_driver_value ? "true" : "false" }]
  }

  puts "*******************************************"
  puts "Optimization config:"
  puts "-limit_sizing_area:                 $area_limit_value"
  puts "-limit_sizing_leakage:              $leakage_limit_value"
  puts "-keep_sizing_site:                  $keep_site_value"
  puts "-keep_sizing_vt:                    $keep_sizing_vt"
  puts "-set_early_sizing_cap_ratio:        $sizing_cap_ratio"
  puts "-set_early_buffer_sizing_cap_ratio: $buffer_cap_ratio"
  puts "-disable_buffer_pruning:            $disable_buffer_pruning"
  puts "-rebuffer_size_driver:              $rebuffer_size_driver"
  puts "*******************************************"
}

# Global sizing (Lagrangian-Relaxation) configuration. Knobs only affect the
# `repair_timing -phases GLOBAL_SIZING` policy; values persist as dbProperties
# on the block (gs_* names on disk).
sta::define_cmd_args "set_global_sizing_config" { \
    [-presize_mode mode] \
    [-include_clock_network bool] \
    [-setup_slack_margin margin] \
    [-max_iterations iterations] \
    [-beta value] \
    [-mu_exponent value] \
    [-lambda_floor value] \
    [-timing_bias value] \
    [-budget_safety_factor value] }

proc set_global_sizing_config { args } {
  sta::parse_key_args "set_global_sizing_config" args \
    keys {-presize_mode -include_clock_network -setup_slack_margin \
            -max_iterations -beta -mu_exponent -lambda_floor -timing_bias \
            -budget_safety_factor} flags {}

  if { [info exists keys(-presize_mode)] } {
    rsz::set_string_prop $keys(-presize_mode) "-presize_mode" \
      "gs_presize_mode" {disabled min_size_max_vt max_size_min_vt}
  }
  if { [info exists keys(-include_clock_network)] } {
    rsz::set_boolean_prop $keys(-include_clock_network) \
      "-include_clock_network" "gs_include_clock_network"
  }
  if { [info exists keys(-setup_slack_margin)] } {
    rsz::set_double_prop $keys(-setup_slack_margin) \
      "-setup_slack_margin" "gs_setup_slack_margin"
  }
  if { [info exists keys(-max_iterations)] } {
    rsz::set_positive_int_prop $keys(-max_iterations) \
      "-max_iterations" "gs_max_iterations"
  }
  if { [info exists keys(-beta)] } {
    rsz::set_positive_double_prop $keys(-beta) "-beta" "gs_beta"
  }
  if { [info exists keys(-mu_exponent)] } {
    rsz::set_positive_double_prop $keys(-mu_exponent) \
      "-mu_exponent" "gs_mu_exponent"
  }
  if { [info exists keys(-lambda_floor)] } {
    rsz::set_positive_double_prop $keys(-lambda_floor) \
      "-lambda_floor" "gs_lambda_floor"
  }
  if { [info exists keys(-timing_bias)] } {
    rsz::set_positive_double_prop $keys(-timing_bias) \
      "-timing_bias" "gs_timing_bias"
  }
  if { [info exists keys(-budget_safety_factor)] } {
    rsz::set_positive_double_prop $keys(-budget_safety_factor) \
      "-budget_safety_factor" "gs_budget_safety_factor"
  }
}

sta::define_cmd_args "reset_global_sizing_config" { \
    [-presize_mode] \
    [-include_clock_network] \
    [-setup_slack_margin] \
    [-max_iterations] \
    [-beta] \
    [-mu_exponent] \
    [-lambda_floor] \
    [-timing_bias] \
    [-budget_safety_factor] }

proc reset_global_sizing_config { args } {
  sta::parse_key_args "reset_global_sizing_config" args \
    keys {} flags {-presize_mode -include_clock_network -setup_slack_margin \
                     -max_iterations -beta -mu_exponent -lambda_floor \
                     -timing_bias -budget_safety_factor}
  set reset_all [expr { [array size flags] == 0 }]

  if { $reset_all || [info exists flags(-presize_mode)] } {
    rsz::clear_string_prop "gs_presize_mode"
  }
  if { $reset_all || [info exists flags(-include_clock_network)] } {
    rsz::clear_bool_prop "gs_include_clock_network"
  }
  if { $reset_all || [info exists flags(-setup_slack_margin)] } {
    rsz::clear_double_prop "gs_setup_slack_margin"
  }
  if { $reset_all || [info exists flags(-max_iterations)] } {
    rsz::clear_int_prop "gs_max_iterations"
  }
  if { $reset_all || [info exists flags(-beta)] } {
    rsz::clear_double_prop "gs_beta"
  }
  if { $reset_all || [info exists flags(-mu_exponent)] } {
    rsz::clear_double_prop "gs_mu_exponent"
  }
  if { $reset_all || [info exists flags(-lambda_floor)] } {
    rsz::clear_double_prop "gs_lambda_floor"
  }
  if { $reset_all || [info exists flags(-timing_bias)] } {
    rsz::clear_double_prop "gs_timing_bias"
  }
  if { $reset_all || [info exists flags(-budget_safety_factor)] } {
    rsz::clear_double_prop "gs_budget_safety_factor"
  }
}

sta::define_cmd_args "report_global_sizing_config" {}

proc report_global_sizing_config { args } {
  sta::parse_key_args "report_global_sizing_config" args keys {} flags {}
  set block [rsz::get_block]

  set presize_mode_value "undefined"
  set prop [odb::dbStringProperty_find $block "gs_presize_mode"]
  if { $prop ne "NULL" && $prop ne "" } {
    set presize_mode_value [$prop getValue]
  }

  set include_clock_network_value "undefined"
  set prop [odb::dbBoolProperty_find $block "gs_include_clock_network"]
  if { $prop ne "NULL" && $prop ne "" } {
    set v [$prop getValue]
    set include_clock_network_value [expr { $v ? "true" : "false" }]
  }

  set setup_slack_margin_value "undefined"
  set prop [odb::dbDoubleProperty_find $block "gs_setup_slack_margin"]
  if { $prop ne "NULL" && $prop ne "" } {
    set setup_slack_margin_value [$prop getValue]
  }

  set max_iterations_value "undefined"
  set prop [odb::dbIntProperty_find $block "gs_max_iterations"]
  if { $prop ne "NULL" && $prop ne "" } {
    set max_iterations_value [$prop getValue]
  }

  set beta_value "undefined"
  set prop [odb::dbDoubleProperty_find $block "gs_beta"]
  if { $prop ne "NULL" && $prop ne "" } {
    set beta_value [$prop getValue]
  }

  set mu_exponent_value "undefined"
  set prop [odb::dbDoubleProperty_find $block "gs_mu_exponent"]
  if { $prop ne "NULL" && $prop ne "" } {
    set mu_exponent_value [$prop getValue]
  }

  set lambda_floor_value "undefined"
  set prop [odb::dbDoubleProperty_find $block "gs_lambda_floor"]
  if { $prop ne "NULL" && $prop ne "" } {
    set lambda_floor_value [$prop getValue]
  }

  set timing_bias_value "undefined"
  set prop [odb::dbDoubleProperty_find $block "gs_timing_bias"]
  if { $prop ne "NULL" && $prop ne "" } {
    set timing_bias_value [$prop getValue]
  }

  set budget_safety_factor_value "undefined"
  set prop [odb::dbDoubleProperty_find $block "gs_budget_safety_factor"]
  if { $prop ne "NULL" && $prop ne "" } {
    set budget_safety_factor_value [$prop getValue]
  }

  puts "*******************************************"
  puts "Global sizing config:"
  puts "-presize_mode:           $presize_mode_value"
  puts "-include_clock_network:  $include_clock_network_value"
  puts "-setup_slack_margin:     $setup_slack_margin_value"
  puts "-max_iterations:         $max_iterations_value"
  puts "-beta:                   $beta_value"
  puts "-mu_exponent:            $mu_exponent_value"
  puts "-lambda_floor:           $lambda_floor_value"
  puts "-timing_bias:            $timing_bias_value"
  puts "-budget_safety_factor:   $budget_safety_factor_value"
  puts "*******************************************"
}

sta::define_cmd_args "report_equiv_cells" { -match_cell_footprint -all -vt }

proc report_equiv_cells { args } {
  sta::parse_key_args "report_equiv_cells" args keys {} flags {-match_cell_footprint -all -vt}
  set match_cell_footprint [info exists flags(-match_cell_footprint)]
  set report_all_cells [info exists flags(-all)]
  sta::check_argc_eq1 "report_equiv_cells" $args
  set lib_cell [sta::get_lib_cells_arg "report_equiv_cells" [lindex $args 0] sta::sta_warn]
  set report_vt_equiv [info exists flags(-vt)]
  rsz::report_equiv_cells_cmd $lib_cell $match_cell_footprint $report_all_cells $report_vt_equiv
}

sta::define_cmd_args "replace_arith_modules" { [-path_count num_critical_paths] \
                                      [-slack_threshold float] \
                                      [-target opto_goal] }

proc replace_arith_modules { args } {
  sta::parse_key_args "replace_arith_modules" args \
    keys {-path_count -slack_threshold -target} \
    flags {}

  if { [info exists keys(-path_count)] } {
    set path_count $keys(-path_count)
  } else {
    set path_count 1000
  }
  if { [info exists keys(-target)] } {
    set target $keys(-target)
    if { [lsearch -exact {setup hold power area} $target] == -1 } {
      utl::error "RSZ" 164 "-target needs to be one of setup, hold, power, area"
    }
  } else {
    set target "setup"
  }
  if { [info exists keys(-slack_threshold)] } {
    set slack_threshold [rsz::parse_time_margin_arg "-slack_threshold" keys]
  } else {
    set slack_threshold 0.0
  }

  puts [format "replace_arith_modules -path_count %s -target %s -slack_threshold %s" \
    $path_count $target $slack_threshold]
  rsz::swap_arith_modules_cmd $path_count $target $slack_threshold
}

sta::define_cmd_args "report_buffers" { [-filtered] }

proc report_buffers { args } {
  sta::parse_key_args "report_buffers" args keys {} flags {-filtered}
  set filtered [info exists flags(-filtered)]
  rsz::report_buffers_cmd $filtered
}

sta::define_cmd_args "report_vt_usage" {[-verbose] [-activity_weighted] \
                                          [-vt_order vt_names] [module_inst]}

proc report_vt_usage { args } {
  sta::parse_key_args "report_vt_usage" args keys {-vt_order} \
    flags {-verbose -activity_weighted}
  sta::check_argc_eq0or1 "report_vt_usage" $args
  set modinst_name [lindex $args 0]
  set vt_order {}
  if { [info exists keys(-vt_order)] } {
    set vt_order $keys(-vt_order)
  }
  rsz::report_vt_usage_cmd $modinst_name $vt_order \
    [info exists flags(-activity_weighted)] [info exists flags(-verbose)]
}

sta::define_cmd_args "repair_power" {[-setup_margin setup_margin]\
                                     [-hold_margin hold_margin]\
                                     [-vt_budget {lib_cells percent ...}]\
                                     [-verbose]}

proc repair_power { args } {
  sta::parse_key_args "repair_power" args \
    keys {-setup_margin -hold_margin -vt_budget} \
    flags {-verbose}
  sta::check_argc_eq0 "repair_power" $args
  set setup_margin [rsz::parse_time_margin_arg "-setup_margin" keys]
  set hold_margin [rsz::parse_time_margin_arg "-hold_margin" keys]
  set vt_budget_cells {}
  set vt_budget_groups {}
  set vt_budget_percents {}
  if { [info exists keys(-vt_budget)] } {
    rsz::parse_vt_budget keys vt_budget_cells vt_budget_groups vt_budget_percents
  }
  if { [design_is_routed] } {
    est::set_parasitics_src "detailed_routing"
  }
  est::check_parasitics
  rsz::repair_power_cmd $setup_margin $hold_margin \
    $vt_budget_cells $vt_budget_groups $vt_budget_percents \
    [info exists flags(-verbose)]
}

sta::define_cmd_args "report_delay_estimator_accuracy" {\
  -inst instance \
  -lib_cell lib_cell \
  -estimator estimator \
  [-delay_levels level] }

proc report_delay_estimator_accuracy { args } {
  sta::parse_key_args "report_delay_estimator_accuracy" args \
    keys {-inst -lib_cell -estimator -delay_levels} flags {}
  sta::check_argc_eq0 "report_delay_estimator_accuracy" $args

  rsz::check_required_keys keys {-inst -lib_cell -estimator}

  set inst [sta::get_instance_error "-inst" $keys(-inst)]
  set lib_cells [sta::get_lib_cells_arg \
    "report_delay_estimator_accuracy" $keys(-lib_cell) sta::sta_warn]
  if { [llength $lib_cells] != 1 } {
    utl::error RSZ 3204 "-lib_cell must resolve to exactly one liberty cell."
  }
  set lib_cell [lindex $lib_cells 0]

  # Estimator name validation is delegated to C++ so that the canonical list
  # lives in DelayEstimatorReporter::knownEstimatorNames only.
  set estimator $keys(-estimator)
  if { ![rsz::is_valid_accuracy_estimator_cmd $estimator] } {
    utl::error RSZ 3205 \
      "-estimator must be one of: [rsz::accuracy_estimator_names_cmd]."
  }

  set delay_levels 0
  if { [info exists keys(-delay_levels)] } {
    rsz::check_delay_levels $keys(-delay_levels)
    set delay_levels $keys(-delay_levels)
    if { $estimator eq "legacy" } {
      utl::error RSZ 3208 \
        "-delay_levels is only valid for non-legacy estimators."
    }
  }

  est::check_parasitics
  rsz::report_delay_estimator_accuracy_cmd \
    $inst $lib_cell $estimator $delay_levels
}

sta::define_cmd_args "report_delay_estimator_accuracy_for_rebuffering" {\
  -inst instance \
  [-driver_pin pin] \
  [-delay_levels level] }

proc report_delay_estimator_accuracy_for_rebuffering { args } {
  sta::parse_key_args "report_delay_estimator_accuracy_for_rebuffering" args \
    keys {-inst -driver_pin -delay_levels} flags {}
  sta::check_argc_eq0 "report_delay_estimator_accuracy_for_rebuffering" $args

  rsz::check_required_keys keys {-inst}
  set inst [sta::get_instance_error "-inst" $keys(-inst)]

  set driver_pin "NULL"
  if { [info exists keys(-driver_pin)] } {
    set driver_pin [sta::get_port_pin_error "-driver_pin" $keys(-driver_pin)]
  }

  set delay_levels 1
  if { [info exists keys(-delay_levels)] } {
    rsz::check_delay_levels $keys(-delay_levels)
    set delay_levels $keys(-delay_levels)
  }

  est::check_parasitics
  rsz::report_delay_estimator_accuracy_for_rebuffering_cmd \
    $inst $driver_pin $delay_levels
}

sta::define_cmd_args "insert_buffer" { -buffer_cell lib_cell \
                                       [-net net] \
                                       [-load_pins list_of_pins] \
                                       [-location {x y}] \
                                       [-buffer_name name] \
                                       [-net_name name] \
                                       [-load_pins_on_diff_nets] }

proc insert_buffer { args } {
  sta::parse_key_args "insert_buffer" args \
    keys {-buffer_cell -location -buffer_name -net_name -net -load_pins} \
    flags {-load_pins_on_diff_nets}

  set has_net [info exists keys(-net)]
  set has_loads [info exists keys(-load_pins)]

  # Validate arguments
  if { !$has_net && !$has_loads } {
    utl::error RSZ 3011 "One of -net or -load_pins must be specified."
  }

  set buffer_cell [rsz::parse_buffer_cell keys]
  if { $buffer_cell eq "NULL" } {
    utl::error RSZ 3012 "Specify a buffer cell with -buffer_cell."
  }

  set new_buf_base_name "NULL"
  if { [info exists keys(-buffer_name)] } {
    set new_buf_base_name $keys(-buffer_name)
  }

  set new_net_base_name "NULL"
  if { [info exists keys(-net_name)] } {
    set new_net_base_name $keys(-net_name)
  }

  set has_loc 0
  set x 0.0
  set y 0.0
  if { [info exists keys(-location)] } {
    set location $keys(-location)
    if { [llength $location] != 2 } {
      utl::error RSZ 3013 "-location requires a list of two coordinates {x y}."
    }
    set x [lindex $location 0]
    set y [lindex $location 1]
    set x [sta::distance_ui_sta $x]
    set y [sta::distance_ui_sta $y]
    set has_loc 1
  }

  if { $has_loads } {
    set net "NULL"
    if { $has_net } {
      set net [sta::get_net_arg "-net" $keys(-net)]
    }
    set loads [sta::get_port_pins_error "insert_buffer" $keys(-load_pins)]
    set load_count [llength $loads]
    if { $load_count == 1 } {
      if { $has_net } {
        utl::warn RSZ 69 "-net argument is ignored if there is only one load pin."
      }

      # For a single load pin, use insert_buffer_before_load_cmd
      set pin [lindex $loads 0]
      return [rsz::insert_buffer_before_load_cmd $pin $buffer_cell $x $y $has_loc \
        $new_buf_base_name $new_net_base_name]
    } else {
      set loads_on_diff_nets [info exists flags(-load_pins_on_diff_nets)]
      return [rsz::insert_buffer_before_loads_cmd $net $loads $buffer_cell $x $y $has_loc \
        $new_buf_base_name $new_net_base_name \
        $loads_on_diff_nets]
    }
  }

  if { $has_net } {
    set net [sta::get_net_arg "-net" $keys(-net)]
    return [rsz::insert_buffer_after_driver_cmd $net $buffer_cell $x $y $has_loc \
      $new_buf_base_name $new_net_base_name]
  }
}

namespace eval rsz {
# for testing
proc repair_setup_pin { end_pin } {
  est::check_parasitics
  repair_setup_pin_cmd $end_pin
}

proc set_debug { args } {
  sta::parse_key_args "set_debug" args \
    keys { -net } \
    flags { -subdivide_step } ;# checker off

  set net ""
  if { [info exists keys(-net)] } {
    set net $keys(-net)
  }

  set subdivide_step [info exists flags(-subdivide_step)]

  rsz::set_debug_cmd $net $subdivide_step
}

proc report_swappable_pins { } {
  report_swappable_pins_cmd
}

proc parse_time_margin_arg { key keys_var } {
  return [sta::time_ui_sta [parse_margin_arg $key $keys_var]]
}

proc parse_vt_budget { keys_var cells_var groups_var percents_var } {
  upvar 1 $keys_var keys
  upvar 1 $cells_var vt_budget_cells
  upvar 1 $groups_var vt_budget_groups
  upvar 1 $percents_var vt_budget_percents

  set vt_budget $keys(-vt_budget)
  if { [llength $vt_budget] == 0 || [llength $vt_budget] % 2 != 0 } {
    utl::error RSZ 3271 \
      "-vt_budget must be pairs of library cells and a percent."
  }
  foreach {cells percent} $vt_budget {
    sta::check_percent "-vt_budget" $percent
    set lib_cells [sta::get_lib_cells_arg "-vt_budget" $cells sta::sta_warn]
    if { [llength $lib_cells] == 0 } {
      utl::error RSZ 3272 "-vt_budget $cells matches no library cell."
    }
    foreach lib_cell $lib_cells {
      lappend vt_budget_cells $lib_cell
      lappend vt_budget_groups [llength $vt_budget_percents]
    }
    lappend vt_budget_percents $percent
  }
}

proc parse_percent_margin_arg { key keys_var } {
  set margin [parse_margin_arg $key $keys_var]
  if { !($margin >= 0 && $margin < 100) } {
    utl::warn RSZ 67 "$key must be  between 0 and 100 percent."
  }
  return $margin
}

proc parse_margin_arg { key keys_var } {
  upvar 2 $keys_var keys

  set margin 0.0
  if { [info exists keys($key)] } {
    set margin $keys($key)
    sta::check_float $key $margin
  }
  return $margin
}

proc parse_max_util { keys_var } {
  upvar 1 $keys_var keys
  set max_util 0.0
  if { [info exists keys(-max_utilization)] } {
    set max_util $keys(-max_utilization)
    if { !([string is double $max_util] && $max_util >= 0.0 && $max_util <= 100) } {
      utl::error RSZ 4 "-max_utilization must be between 0 and 100%."
    }
    set max_util [expr $max_util / 100.0]
  }
  return $max_util
}

proc parse_max_wire_length { keys_var } {
  upvar 1 $keys_var keys
  set max_wire_length 0
  if { [info exists keys(-max_wire_length)] } {
    set max_wire_length $keys(-max_wire_length)
    sta::check_positive_float "-max_wire_length" $max_wire_length
    set max_wire_length [sta::distance_ui_sta $max_wire_length]
  }
  return $max_wire_length
}

proc check_max_wire_length { max_wire_length use_default } {
  if { [est::wire_signal_resistance [sta::cmd_scene]] > 0 } {
    set min_delay_max_wire_length [rsz::find_max_wire_length]
    if { $max_wire_length > 0 } {
      if { $max_wire_length < $min_delay_max_wire_length } {
        set wire_length_fmt [format %.0fu [sta::distance_sta_ui $min_delay_max_wire_length]]
        utl::warn RSZ 65 "max wire length less than $wire_length_fmt increases wire delays."
      }
    } else {
      if { $use_default } {
        set max_wire_length $min_delay_max_wire_length
        set max_wire_length_fmt [format %.0f [sta::distance_sta_ui $max_wire_length]]
        utl::info RSZ 58 "Using max wire length ${max_wire_length_fmt}um."
      }
    }
  }
  return $max_wire_length
}

# namespace
}
