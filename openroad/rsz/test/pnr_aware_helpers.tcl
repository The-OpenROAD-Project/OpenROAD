# Helpers for the -pnr_aware tests: starve bands of the core of routing
# resources, pack the core with tap cells, and report where added cells went.
source "helpers.tcl"

namespace eval pnr {
variable starved {}
variable layers {}
variable gcells ""
variable gcell_x {}
variable gcell_y {}
variable tile 0
variable band_tile 0
}

# Starve one GCell row in every `period` of the core of routing resources on
# `layers`, starting `first` rows into the core, with GCells `gcell_um` tall.
# Run before global_route. A band is a whole GCell row, since a region starves
# every row it touches.
proc starve_bands { first period gcell_um layers { adjustment 0.9 } } {
  variable pnr::starved
  set pnr::layers $layers
  set pnr::starved {}

  set block [ord::get_db_block]
  set core [$block getCoreArea]
  set die [$block getDieArea]
  set dbu [$block getDbUnitsPerMicron]
  set pnr::band_tile [expr { round($gcell_um * $dbu) }]

  # GCell rows start at the die edge.
  set rows_below [expr {
    ([$core yMin] - [$die yMin] + $pnr::band_tile - 1)
    / $pnr::band_tile + $first
  }]
  set count 0
  for {
    set y [expr { [$die yMin] + $rows_below * $pnr::band_tile }]
  } { $y + $pnr::band_tile <= [$core yMax] } {
    incr y [expr { $period * $pnr::band_tile }]
  } {
    set y_hi [expr { $y + $pnr::band_tile }]
    lappend pnr::starved [list $y $y_hi]
    foreach layer $layers {
      set_global_routing_region_adjustment \
        [list [expr { double([$core xMin]) / $dbu }] \
          [expr { double($y) / $dbu }] \
          [expr { double([$core xMax]) / $dbu }] \
          [expr { double($y_hi - 1) / $dbu }]] \
        -layer $layer -adjustment $adjustment
    }
    incr count
  }
  puts "starved $count GCell rows"
}

# Read the GCell grid. Run after global_route.
proc congestion_init { } {
  set gcells [[ord::get_db_block] getGCellGrid]
  set pnr::gcells $gcells
  set pnr::gcell_x [$gcells getGridX]
  set pnr::gcell_y [$gcells getGridY]
  set pnr::tile [expr { [lindex $pnr::gcell_x 1] - [lindex $pnr::gcell_x 0] }]
  if { $pnr::band_tile != 0 && $pnr::band_tile != $pnr::tile } {
    puts "starved bands assumed GCells $pnr::band_tile tall, not $pnr::tile"
  }
}

proc gcell_index { lines coord } {
  set index [expr { [llength $lines] - 1 }]
  while { $index > 0 && [lindex $lines $index] > $coord } {
    incr index -1
  }
  return $index
}

# Congestion of the GCell holding a point, as grt::RoutingCongestion computes
# it: the worse of the horizontal and vertical usage/capacity ratios.
proc congestion { x y } {
  set xi [gcell_index $pnr::gcell_x $x]
  set yi [gcell_index $pnr::gcell_y $y]
  set tech [ord::get_db_tech]
  # Direction -> {usage capacity}.
  array set budget {HORIZONTAL {0.0 0.0} VERTICAL {0.0 0.0}}
  foreach layer_name $pnr::layers {
    set layer [$tech findLayer $layer_name]
    set direction [$layer getDirection]
    lassign $budget($direction) usage capacity
    set budget($direction) [list \
      [expr { $usage + [$pnr::gcells getUsage $layer $xi $yi] }] \
      [expr { $capacity + [$pnr::gcells getCapacity $layer $xi $yi] }]]
  }
  set score 0.0
  foreach direction {HORIZONTAL VERTICAL} {
    lassign $budget($direction) usage capacity
    if { $capacity > 0 } {
      set score [expr { max($score, $usage / $capacity) }]
    } elseif { $usage > 0 } {
      set score 1.0
    }
  }
  return [expr { min($score, 1.0) }]
}

proc in_starved { y } {
  foreach band $pnr::starved {
    lassign $band lo hi
    if { $y >= $lo && $y < $hi } {
      return 1
    }
  }
  return 0
}

# Mean congestion over the GCells of the core.
proc report_core_congestion { } {
  set core [[ord::get_db_block] getCoreArea]
  set sum 0.0
  set count 0
  foreach x_line $pnr::gcell_x {
    foreach y_line $pnr::gcell_y {
      set x [expr { $x_line + $pnr::tile / 2 }]
      set y [expr { $y_line + $pnr::tile / 2 }]
      if {
        $x < [$core xMin] || $x > [$core xMax] ||
        $y < [$core yMin] || $y > [$core yMax]
      } {
        continue
      }
      set sum [expr { $sum + [congestion $x $y] }]
      incr count
    }
  }
  puts [format "core congestion: mean %.2f over %d gcells" \
    [expr { $sum / $count }] $count]
}

# Each instance not in `before`: its net, location, congestion and band, and
# whether it is on a row origin and the site grid.
proc report_insertions { before } {
  set block [ord::get_db_block]
  set dbu [$block getDbUnitsPerMicron]
  set site_width [[[lindex [$block getRows] 0] getSite] getWidth]
  set row_origins {}
  foreach row [$block getRows] {
    dict set row_origins [[$row getBBox] yMin] 1
  }

  set added {}
  foreach inst [$block getInsts] {
    if { [dict exists $before [$inst getName]] } {
      continue
    }
    lassign [$inst getLocation] x y
    # The net on the cell's input, possibly a fragment of the repaired net.
    set net "?"
    set iterm [$inst getFirstInput]
    if { $iterm != "NULL" && [$iterm getNet] != "NULL" } {
      set net [[$iterm getNet] getName]
    }
    dict set added [$inst getName] [list $net $x $y]
  }

  set sum 0.0
  set in_starved_band 0
  set over_threshold 0
  set failures 0
  foreach name [lsort -dictionary [dict keys $added]] {
    lassign [dict get $added $name] net x y
    set score [congestion $x $y]
    set sum [expr { $sum + $score }]
    set band [expr { [in_starved $y] ? "starved" : "clear" }]
    puts [format "%-10s net %-10s at %7.2f %7.2f  congestion %.2f  %s" \
      $name $net [expr { double($x) / $dbu }] [expr { double($y) / $dbu }] \
      $score $band]
    if { [in_starved $y] } {
      incr in_starved_band
    }
    # The -pnr_aware ceiling's floor; a net's own ceiling is higher where the
    # mean congestion between its driver and loads is.
    if { $score >= 0.50 } {
      incr over_threshold
    }
    if { ![dict exists $row_origins $y] } {
      puts "FAIL $name y=$y is not a row origin"
      incr failures
    }
    if { $x % $site_width != 0 } {
      puts "FAIL $name x=$x is not site aligned"
      incr failures
    }
  }

  set count [dict size $added]
  puts [format "added %d cells: mean congestion %.2f, %d in a starved band,\
    %d at or above 0.50, %d illegal" \
    $count [expr { $count ? $sum / $count : 0 }] \
    $in_starved_band $over_threshold $failures]

  # Per move, from the instance name prefix.
  set groups {}
  foreach name [dict keys $added] {
    lassign [dict get $added $name] net x y
    set move [string trimright $name 0123456789]
    dict lappend groups $move [congestion $x $y]
  }
  foreach move [lsort [dict keys $groups]] {
    set scores [dict get $groups $move]
    set group_sum 0.0
    foreach score $scores {
      set group_sum [expr { $group_sum + $score }]
    }
    puts [format "  %-12s %2d cells, mean congestion %.2f" \
      $move [llength $scores] [expr { $group_sum / [llength $scores] }]]
  }
}

# Fill the core with LOCKED tap cells up to `target_percent` utilization, so
# that finding room for a buffer takes work. Taps have no signal pins, so
# routing congestion is unchanged, and unlike fillers they count toward
# placement density. Each free run is filled from its left end, which spreads
# the remaining space over the core in small gaps.
proc pack_core { target_percent } {
  set block [ord::get_db_block]
  set core [$block getCoreArea]
  set rows [$block getRows]
  set site [[lindex $rows 0] getSite]
  set site_width [$site getWidth]
  set row_height [$site getHeight]
  set row_count [llength $rows]
  set sites_per_row [expr { [$core dx] / $site_width }]

  # A one-site tap fills any run.
  set tap [[ord::get_db] findMaster "TAPCELL_X1"]
  set tap_sites [expr { [$tap getWidth] / $site_width }]

  # Sites the existing placement already uses.
  array set used {}
  set used_sites 0
  foreach inst [$block getInsts] {
    if { ![$inst isPlaced] } {
      continue
    }
    set bbox [$inst getBBox]
    set row [expr { ([$bbox yMin] - [$core yMin]) / $row_height }]
    set lo [expr { ([$bbox xMin] - [$core xMin]) / $site_width }]
    set hi [expr { ([$bbox xMax] - [$core xMin] + $site_width - 1) / $site_width }]
    for { set x $lo } { $x < $hi } { incr x } {
      if { ![info exists used($row,$x)] } {
        set used($row,$x) 1
        incr used_sites
      }
    }
  }

  # Fraction of the free sites to fill to reach the target.
  set total_sites [expr { $row_count * $sites_per_row }]
  set free_sites [expr { $total_sites - $used_sites }]
  set want [expr { $target_percent / 100.0 * $total_sites - $used_sites }]
  if { $free_sites <= 0 || $want <= 0 } {
    puts "pack_core: already at or above $target_percent%"
    return
  }
  set fraction [expr { min(1.0, double($want) / $free_sites) }]

  set added 0
  set filled_sites 0
  for { set row 0 } { $row < $row_count } { incr row } {
    set orient [[lindex $rows $row] getOrient]
    set x 0
    while { $x < $sites_per_row } {
      if { [info exists used($row,$x)] } {
        incr x
        continue
      }
      # The free run starting here, and how much of it to fill.
      set run_end $x
      while { $run_end < $sites_per_row && ![info exists used($row,$run_end)] } {
        incr run_end
      }
      set fill_end [expr { $x + int(($run_end - $x) * $fraction) }]
      while { $x + $tap_sites <= $fill_end } {
        set inst [odb::dbInst_create $block $tap "pack_${row}_${x}"]
        $inst setOrient $orient
        $inst setLocation [expr { [$core xMin] + $x * $site_width }] \
          [expr { [$core yMin] + $row * $row_height }]
        # LOCKED, so dpl treats it as a fixed obstacle.
        $inst setPlacementStatus LOCKED
        incr x $tap_sites
        incr filled_sites $tap_sites
        incr added
      }
      set x $run_end
    }
  }
  puts [format "pack_core: added %d taps, core now %.0f%% full" \
    $added [expr { 100.0 * ($used_sites + $filled_sites) / $total_sites }]]
}

# Names of the current instances, for the reports below.
proc snapshot_insts { } {
  set before {}
  foreach inst [[ord::get_db_block] getInsts] {
    dict set before [$inst getName] 1
  }
  return $before
}

# Master and location of every current instance, for report_resizes.
proc snapshot_masters { } {
  set masters {}
  foreach inst [[ord::get_db_block] getInsts] {
    dict set masters [$inst getName] \
      [list [[$inst getMaster] getName] {*}[$inst getLocation]]
  }
  return $masters
}

# Each instance whose master changed since `masters`, with the congestion of
# its GCell. An upsized instance must not have moved.
proc report_resizes { masters } {
  set block [ord::get_db_block]
  set dbu [$block getDbUnitsPerMicron]
  set resized 0
  set moved 0
  foreach name [lsort -dictionary [dict keys $masters]] {
    set inst [$block findInst $name]
    if { $inst == "NULL" } {
      continue
    }
    lassign [dict get $masters $name] master x y
    set now [[$inst getMaster] getName]
    if { $now eq $master } {
      continue
    }
    incr resized
    lassign [$inst getLocation] now_x now_y
    set flag ""
    if { $now_x != $x || $now_y != $y } {
      incr moved
      set flag "  FAIL moved"
    }
    puts [format "%-24s %-10s -> %-10s at %7.2f %7.2f  congestion %.2f%s" \
      $name $master $now [expr { double($x) / $dbu }] \
      [expr { double($y) / $dbu }] [congestion $x $y] $flag]
  }
  puts "resized $resized instances, $moved moved"
}

# Each cell added since `before`, flagged if it is off a row origin, off the
# site grid, overlapping an existing cell, or at the same origin as another
# added cell. Needs no congestion map. Overlaps are expected: the siting checks
# that a GCell has room, not that the exact footprint is free.
proc report_insertion_legality { before } {
  set block [ord::get_db_block]
  set dbu [$block getDbUnitsPerMicron]
  set site_width [[[lindex [$block getRows] 0] getSite] getWidth]
  set row_origins {}
  foreach row [$block getRows] {
    dict set row_origins [[$row getBBox] yMin] 1
  }

  set added {}
  foreach inst [$block getInsts] {
    if { ![dict exists $before [$inst getName]] } {
      lappend added $inst
    }
  }

  # Origins of the added cells, to find any handed out twice.
  set origins {}
  foreach inst $added {
    lassign [$inst getLocation] x y
    dict lappend origins "$x,$y" [$inst getName]
  }

  set off_row 0
  set off_grid 0
  set overlapping 0
  set collided 0
  set clean {}
  foreach inst [lsort -command { apply { { a b } {
    string compare [$a getName] [$b getName]
  } } } $added] {
    lassign [$inst getLocation] x y
    set flags {}
    if { ![dict exists $row_origins $y] } {
      incr off_row
      lappend flags "not-a-row-origin"
    }
    if { $x % $site_width != 0 } {
      incr off_grid
      lappend flags "off-site-grid"
    }
    set sharers [dict get $origins "$x,$y"]
    if { [llength $sharers] > 1 } {
      incr collided
      lappend flags "same origin as\
        [join [lsearch -all -inline -not -exact $sharers [$inst getName]] ", "]"
    }
    set bbox [$inst getBBox]
    foreach other [$block getInsts] {
      if { $other == $inst || ![$other isPlaced] } {
        continue
      }
      set obox [$other getBBox]
      if {
        [$bbox xMin] < [$obox xMax] && [$obox xMin] < [$bbox xMax] &&
        [$bbox yMin] < [$obox yMax] && [$obox yMin] < [$bbox yMax]
      } {
        incr overlapping
        lappend flags "overlaps [$other getName]"
        break
      }
    }
    if { ![llength $flags] } {
      lappend clean [$inst getName]
    }
    puts [format "%-28s %-24s at %7.3f %7.3f  %s" \
      [$inst getName] [[$inst getMaster] getName] \
      [expr { double($x) / $dbu }] [expr { double($y) / $dbu }] \
      [expr { [llength $flags] ? [join $flags ", "] : "ok" }]]
  }
  puts [format "added %d cells: %d off a row origin, %d off the site grid,\
    %d overlapping an existing cell, %d sharing an origin with another new cell" \
    [llength $added] $off_row $off_grid $overlapping $collided]

  # Per move, from the instance name prefix.
  set by_move {}
  foreach inst $added {
    set move [string trimright [$inst getName] 0123456789]
    if { ![dict exists $by_move $move] } {
      dict set by_move $move [list 0 0]
    }
    lassign [dict get $by_move $move] count bad
    incr count
    if { [lsearch -exact $clean [$inst getName]] < 0 } {
      incr bad
    }
    dict set by_move $move [list $count $bad]
  }
  foreach move [lsort [dict keys $by_move]] {
    lassign [dict get $by_move $move] count bad
    puts [format "  %-12s %2d cells, %d not in empty space" $move $count $bad]
  }
}

# Each split buffer added since `before`, with its final master and the cell
# it overlaps, if any. A split buffer is resized after it is sited, so its
# final cell must still fit where it stands.
proc report_split_buffers { before } {
  set block [ord::get_db_block]
  set names {}
  foreach inst [$block getInsts] {
    set name [$inst getName]
    if { ![dict exists $before $name] && [string match "split*" $name] } {
      lappend names $name
    }
  }
  set overlapping 0
  foreach name [lsort $names] {
    set inst [$block findInst $name]
    set bbox [$inst getBBox]
    set hit ""
    foreach other [$block getInsts] {
      if { $other == $inst || ![$other isPlaced] } {
        continue
      }
      set obox [$other getBBox]
      if {
        [$bbox xMin] < [$obox xMax] && [$obox xMin] < [$bbox xMax] &&
        [$bbox yMin] < [$obox yMax] && [$obox yMin] < [$bbox yMax]
      } {
        set hit [$other getName]
        incr overlapping
        break
      }
    }
    puts [format "%-8s %-8s %s" $name [[$inst getMaster] getName] \
      [expr { $hit eq "" ? "clear" : "overlaps $hit" }]]
  }
  puts "split buffers: [llength $names], $overlapping overlapping a cell"
}

# Slack, siting statistics and insertions, then slack again after re-routing
# with fresh parasitics.
proc report_after { before } {
  set_debug_level RSZ pnr_aware 0

  report_worst_slack -max
  rsz::report_pnr_siting
  report_insertions $before

  # No CTS: re-estimating would report an unrouted clock pin per flop.
  suppress_message EST 26
  global_route -allow_congestion
  estimate_parasitics -global_routing
  report_worst_slack -max
}
