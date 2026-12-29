# SPDX-License-Identifier: BSD-3-Clause
# Copyright (c) 2023-2025, The OpenROAD Authors

sta::define_cmd_args "report_dft_plan" {[-verbose]}

proc report_dft_plan { args } {
  sta::parse_key_args "report_dft_plan" args \
    keys {} \
    flags {-verbose}

  sta::check_argc_eq0 "report_dft_plan" $args

  if { [ord::get_db_block] == "NULL" } {
    utl::error DFT 1 "No design block found."
  }

  set verbose [info exists flags(-verbose)]

  dft::report_dft_plan $verbose
}

sta::define_cmd_args "scan_replace" { }
proc scan_replace { args } {
  sta::parse_key_args "scan_replace" args \
    keys {} flags {}

  if { [ord::get_db_block] == "NULL" } {
    utl::error DFT 8 "No design block found."
  }
  dft::scan_replace
}

sta::define_cmd_args "execute_dft_plan" {}
proc execute_dft_plan { args } {
  sta::parse_key_args "execute_dft_plan" args \
    keys {} \
    flags {}

  if { [ord::get_db_block] == "NULL" } {
    utl::error DFT 9 "No design block found."
  }
  dft::execute_dft_plan
}

sta::define_cmd_args "set_dft_config" { [-max_length max_length]
                                        [-max_chains max_chains]
                                        [-clock_mixing clock_mixing]
                                        [-scan_enable_name_pattern scan_enable_name_pattern]
                                        [-scan_in_name_pattern scan_in_name_pattern]
                                        [-scan_out_name_pattern scan_out_name_pattern]
                                        }
proc set_dft_config { args } {
  sta::parse_key_args "set_dft_config" args \
    keys {
      -max_length
      -max_chains
      -clock_mixing
      -scan_enable_name_pattern
      -scan_in_name_pattern
      -scan_out_name_pattern
    } \
    flags {}

  sta::check_argc_eq0 "set_dft_config" $args

  if { [info exists keys(-max_length)] } {
    set max_length $keys(-max_length)
    sta::check_positive_integer "-max_length" $max_length
    dft::set_dft_config_max_length $max_length
  }

  if { [info exists keys(-max_chains)] } {
    set max_chains $keys(-max_chains)
    sta::check_positive_integer "-max_chains" $max_chains
    dft::set_dft_config_max_chains $max_chains
  }

  if { [info exists keys(-clock_mixing)] } {
    set clock_mixing $keys(-clock_mixing)
    dft::set_dft_config_clock_mixing $clock_mixing
  }

  foreach {flag signal} {
    -scan_enable_name_pattern "scan_enable"
    -scan_in_name_pattern "scan_in"
    -scan_out_name_pattern "scan_out"
  } {
    if { [info exists keys($flag)] } {
      dft::set_dft_config_scan_signal_name_pattern $signal $keys($flag)
    }
  }
}

sta::define_cmd_args "report_dft_config" { }
proc report_dft_config { args } {
  sta::parse_key_args "report_dft_config" args keys {} flags {}
  dft::report_dft_config
}


sta::define_cmd_args "scan_opt" { [-rebalance_chains] }
proc scan_opt { args } {
  sta::parse_key_args "scan_opt" args \
    keys {} flags {-rebalance_chains}

  sta::check_argc_eq0 "scan_opt" $args

  if { [ord::get_db_block] == "NULL" } {
    utl::error DFT 13 "No design block found."
  }
  dft::scan_opt [info exists flags(-rebalance_chains)]
}

sta::define_cmd_args "report_chain_metrics" {}
proc report_chain_metrics { args } {
  sta::parse_key_args "report_chain_metrics" args keys {} flags {}

  if { [ord::get_db_block] == "NULL" } {
    utl::error DFT 17 "No design block found."
  }
  dft::report_chain_metrics
}

sta::define_cmd_args "scan_validate" { [-shift_constraints constraints_file]
                                       [-report report_file] }
proc scan_validate { args } {
  sta::parse_key_args "scan_validate" args \
    keys {-shift_constraints -report} \
    flags {}

  sta::check_argc_eq0 "scan_validate" $args

  if { [ord::get_db_block] == "NULL" } {
    utl::error DFT 53 "No design block found."
  }

  set constraints_file ""
  if { [info exists keys(-shift_constraints)] } {
    set constraints_file $keys(-shift_constraints)
  }
  set report_file ""
  if { [info exists keys(-report)] } {
    set report_file $keys(-report)
  }

  return [dft::scan_validate_cmd $constraints_file $report_file]
}

sta::define_cmd_args "scan_report" { [-file report_file] }
proc scan_report { args } {
  sta::parse_key_args "scan_report" args \
    keys {-file} \
    flags {}

  sta::check_argc_eq0 "scan_report" $args

  if { [ord::get_db_block] == "NULL" } {
    utl::error DFT 54 "No design block found."
  }

  set report_file ""
  if { [info exists keys(-file)] } {
    set report_file $keys(-file)
  }

  dft::scan_report_cmd $report_file
}
