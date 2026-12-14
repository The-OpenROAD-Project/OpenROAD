# One case of incremental_partial.tcl, named by GRT_PARTIAL_CASE, on a
# design read from odb in a new process.
source "helpers.tcl"

proc guides_of { net } {
  set boxes {}
  foreach g [$net getGuides] {
    set b [$g getBox]
    lappend boxes "[[$g getLayer] getName] [$b xMin] [$b yMin] [$b xMax] [$b yMax]"
  }
  return [lsort $boxes]
}

proc all_guides { } {
  set guides {}
  foreach net [[ord::get_db_block] getNets] {
    dict set guides [$net getName] [guides_of $net]
  }
  return $guides
}

proc changed_nets { before } {
  set changed {}
  foreach net [[ord::get_db_block] getNets] {
    if { [guides_of $net] ne [dict get $before [$net getName]] } {
      lappend changed [$net getName]
    }
  }
  return [lsort $changed]
}

proc locations { } {
  set locations {}
  foreach inst [[ord::get_db_block] getInsts] {
    lappend locations [$inst getName] [$inst getLocation]
  }
  return $locations
}

proc guided_count { } {
  set count 0
  foreach net [[ord::get_db_block] getNets] {
    if { [llength [$net getGuides]] > 0 } {
      incr count
    }
  }
  return $count
}

proc kept_count { log } {
  regexp {GRT-0339\] Incremental global routing keeps the guides of (\d+)} \
    $log -> kept
  return $kept
}

proc log_count { log pattern } {
  regexp $pattern $log -> count
  return $count
}

proc clear_guides { names } {
  set block [ord::get_db_block]
  foreach name $names {
    [$block findNet $name] clearGuides
  }
  return [lsort $names]
}

set case $::env(GRT_PARTIAL_CASE)
set block_name [expr { [string match congested* $case] ? "congested" : "routed" }]
read_db [make_result_file "incremental_partial_${block_name}.odb"]
set block [ord::get_db_block]

if { $case eq "partial" } {
  # Five nets lose their guides; every other net keeps its guides, cell
  # placement and resources, and the five are routed around them.
  set cleared [clear_guides {clk _000_ _001_ _002_ {resp_msg[0]}}]
  set before [all_guides]
  set placement [locations]

  global_route -start_incremental
  # An edit in the bracket that leaves the pins where they were: _001_ is
  # then dirty with no pin moved, and must still be routed.
  set iterm [lindex [[$block findNet _001_] getITerms] 0]
  set inst [$iterm getInst]
  $inst setLocation {*}[$inst getLocation]
  global_route -end_incremental

  foreach name $cleared {
    check "$name has guides again" {
      expr { [llength [[$block findNet $name] getGuides]] > 0 }
    } 1
  }
  check "only the nets without guides were routed" {
    changed_nets $before
  } $cleared
  check "no cell moved" {
    expr { [locations] eq $placement }
  } 1

  # Every net has guides now: a later bracket takes today's path.
  set before [all_guides]
  global_route -start_incremental
  global_route -end_incremental
  check "a bracket on a fully guided design reroutes nothing" {
    changed_nets $before
  } {}
} elseif { $case eq "abandoned" } {
  # A partial bracket left open by a full global route: the next bracket
  # starts from that route and is not partial.
  clear_guides {clk _000_ _001_ _002_ {resp_msg[0]}}
  global_route -start_incremental
  global_route
  set before [all_guides]
  global_route -start_incremental
  tee -quiet -variable log {global_route -end_incremental -verbose}
  check "a bracket after an abandoned partial one reroutes nothing" {
    string first "GRT-0009" $log
  } -1
  check "a bracket after an abandoned partial one changes no guide" {
    changed_nets $before
  } {}
} elseif { $case eq "selected" } {
  # set_nets_to_route and -skip_large_fanout_nets select the nets without
  # guides that are routed; every guided net keeps its resources.
  clear_guides {clk _000_ _002_}
  set guided [guided_count]
  set before [all_guides]
  set_nets_to_route {clk _000_ _001_}
  set fanout [expr { [[$block findNet clk] getTermCount] - 1 }]
  tee -quiet -variable log [list global_route -start_incremental \
    -skip_large_fanout_nets $fanout]
  check "every guided net keeps its guides" {
    kept_count $log
  } $guided
  global_route -end_incremental
  check "only the selected net without guides is routed" {
    changed_nets $before
  } {_000_}
} elseif { $case eq "uncovered" } {
  # A guided net whose guides miss a pin after a cell moved is routed also
  # when set_nets_to_route leaves it out: it must hold resources.
  clear_guides {_000_}
  set before [all_guides]
  set inst [$block findInst _775_]
  lassign [$inst getLocation] x y
  $inst setLocation [expr { $x + 20000 }] $y
  set_nets_to_route {_000_}
  tee -quiet -variable log {global_route -start_incremental}
  check "no guided net is left out of the selection" {
    log_count $log {; (\d+) nets without guides are not}
  } 0
  check "the nets whose guides miss a pin are counted" {
    log_count $log {and (\d+) nets whose guides miss a pin}
  } 2
  global_route -end_incremental
  check "the nets whose guides miss a pin are routed" {
    changed_nets $before
  } {_000_ _010_ _064_}
} elseif { $case eq "guided" } {
  set before [all_guides]
  global_route -start_incremental
  global_route -end_incremental
  check "a bracket on a fully guided design read from odb reroutes nothing" {
    changed_nets $before
  } {}
} elseif { $case eq "congested" } {
  # The kept routes overflow, and only the kept routes could make room:
  # the bracket fails without rerouting any of them.
  set_global_routing_layer_adjustment metal2 0.9
  set_global_routing_layer_adjustment metal3 0.9
  set_global_routing_layer_adjustment metal4-metal10 1
  set_routing_layers -signal metal2-metal10
  clear_guides {_000_}
  set before [all_guides]
  set placement [locations]
  global_route -start_incremental
  check_error "the kept routes' congestion fails the bracket" {
    global_route -end_incremental
  } GRT-0232
  check "no kept guide changed" {
    changed_nets $before
  } {}
  check "no cell moved" {
    expr { [locations] eq $placement }
  } 1
} elseif { $case eq "congested_allowed" } {
  set_global_routing_layer_adjustment metal2 0.9
  set_global_routing_layer_adjustment metal3 0.9
  set_global_routing_layer_adjustment metal4-metal10 1
  set_routing_layers -signal metal2-metal10
  set cleared [clear_guides {_000_}]
  set before [all_guides]
  set placement [locations]
  global_route -start_incremental
  global_route -end_incremental -allow_congestion
  check "with -allow_congestion only the net without guides is routed" {
    changed_nets $before
  } $cleared
  check "no cell moved" {
    expr { [locations] eq $placement }
  } 1
} elseif { $case eq "cugr" } {
  # The guides were saved by CUGR, which the bracket would route with.
  clear_guides {_000_}
  [odb::dbBoolProperty_find $block grt_use_cugr] setValue 1
  check_error "a partially guided design is not routed with CUGR" {
    global_route -start_incremental
  } GRT-0338
} else {
  error "unknown case $case"
}

exit_summary
